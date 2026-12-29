// Frame generation. See gowj_framegen.h.
#include <rex/graphics/d3d12/gowj_framegen.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>

#include <rex/cvar.h>
#include <rex/graphics/d3d12/gowj_dlssg.h>
#include <rex/graphics/d3d12/gowj_fsr.h>
#include <rex/graphics/d3d12/gowj_warp.h>
#include <rex/logging.h>

#ifdef GOWJ_HAS_FFX
#define _WINDOWS 1
#include <dxgi1_6.h>
#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <ffx_api_types.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_framegeneration.h>
#endif

REXCVAR_DEFINE_BOOL(gowj_frame_generation, false, "gfx",
                    "Frame generation: made-up pictures between every two of the game's, by FSR or DLSS "
                    "(gowj_frame_generation_dlss). Takes effect at the next start.");
REXCVAR_DEFINE_INT32(gowj_frame_generation_dlss, 0, "gfx",
                     "Which frame generation gowj_frame_generation uses: 0 FSR (every card), 2, 3 or 4 = DLSS 2x, 3x or 4x "
                     "(GeForce RTX 40, 3x and 4x RTX 50). A card without it uses FSR.");
REXCVAR_DEFINE_STRING(gowj_frame_generation_status, "", "gfx", "What frame generation does right now (set by the game)");

namespace rex::graphics::d3d12::gowj {

namespace {
using M4 = double[16];
void Mul(const M4 a, const M4 b, M4 out) {  // row vectors: first a, then b
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + c];
      out[r * 4 + c] = s;
    }
}
}  // namespace

// The depth handed over is 1 - z, so clip.z becomes clip.w - clip.z on both ends of every matrix.
static bool CameraFrom(const float* vp, const float* prev_vp, const float* translation, FrameGenCamera* out) {
  M4 cur, prv, inv_cur, inv_prv;
  for (int i = 0; i < 16; ++i) {
    cur[i] = vp[i];
    prv[i] = prev_vp[i];
  }
  if (!InvertMatrix(cur, inv_cur) || !InvertMatrix(prv, inv_prv)) return false;
  const M4 flip = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 0, 0, 0, 1, 1};
  M4 move = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, translation[0], translation[1], translation[2], 1};
  M4 back = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -translation[0], -translation[1], -translation[2], 1};
  M4 a, b, to_prev, to_cur;
  Mul(flip, inv_cur, a);
  Mul(a, move, b);
  Mul(b, prv, a);
  Mul(a, flip, to_prev);
  Mul(flip, inv_prv, a);
  Mul(a, back, b);
  Mul(b, cur, a);
  Mul(a, flip, to_cur);
  // The columns of the matrix are the camera's axes times the scales of its projection.
  const double sx = std::sqrt(cur[0] * cur[0] + cur[4] * cur[4] + cur[8] * cur[8]);
  const double sy = std::sqrt(cur[1] * cur[1] + cur[5] * cur[5] + cur[9] * cur[9]);
  int r = 0;
  for (int i = 1; i < 3; ++i)
    if (std::fabs(cur[i * 4 + 3]) > std::fabs(cur[r * 4 + 3])) r = i;
  if (sx < 1e-6 || sy < 1e-6 || std::fabs(cur[r * 4 + 3]) < 1e-6) return false;
  const double za = cur[r * 4 + 2] / cur[r * 4 + 3], zb = cur[14] - za * cur[15];
  const double A = 1.0 - za, B = -zb;
  if (std::fabs(B) < 1e-9) return false;
  const M4 view = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, A, 1, 0, 0, B, 0};
  const M4 unview = {1 / sx, 0, 0, 0, 0, 1 / sy, 0, 0, 0, 0, 0, 1 / B, 0, 0, 1, -A / B};
  for (int i = 0; i < 16; ++i) {
    out->view_to_clip[i] = float(view[i]);
    out->clip_to_view[i] = float(unview[i]);
    out->clip_to_prev[i] = float(to_prev[i]);
    out->prev_to_clip[i] = float(to_cur[i]);
  }
  return true;
}

namespace {

using Microsoft::WRL::ComPtr;

// Depth and motion of a frame are read until its last picture is shown, while the game draws the next ones.
constexpr uint32_t kFrames = 6;
enum Maker { kNone, kAmd, kNvidia };
std::mutex g_mu;
std::condition_variable g_turn;
FrameGenFrame g_frames[kFrames];
uint64_t g_prepared = 0;  // recorded
uint64_t g_ready = 0;     // sent to the card, may be presented
uint64_t g_shown = 0;     // its pictures are with the card
uint64_t g_current = 0;   // the frame pictures are being made for
int g_idle = 3;           // presents in a row without a new picture of the world
bool g_missed = false;    // a frame of the game was not handed over
int g_most = 0;           // pictures between two frames this card can make
std::atomic<int> g_maker{kNone};

void Status(const std::string& text) {
  static std::string last;
  if (text == last) return;
  last = text;
  rex::cvar::SetFlagByName("gowj_frame_generation_status", text);
}

ComPtr<ID3D12Resource> Like(ID3D12Device* device, ID3D12Resource* of, DXGI_FORMAT format) {
  D3D12_RESOURCE_DESC d = of->GetDesc();
  d.Format = format;
  d.Flags = D3D12_RESOURCE_FLAG_NONE;
  d.MipLevels = 1;
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  ComPtr<ID3D12Resource> made;
  device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                  IID_PPV_ARGS(&made));
  return made;
}

D3D12_RESOURCE_BARRIER To(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = r;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = from;
  b.Transition.StateAfter = to;
  return b;
}

// ---- AMD, without AMD's swap chain: that one shows the pictures at its own times, and turning them to the newest aim
// right before they are shown is not possible with it.
#ifdef GOWJ_HAS_FFX
ffxContext g_context = nullptr;
uint32_t g_context_w = 0, g_context_h = 0;
bool g_context_hdr = false;
DXGI_FORMAT g_context_format = DXGI_FORMAT_UNKNOWN;
uint64_t g_ffx_frame = 0;

ffxFunctions* Fn() { return static_cast<ffxFunctions*>(FfxFunctions()); }

bool AmdCreate(ID3D12Device* device, uint32_t w, uint32_t h, DXGI_FORMAT format, bool hdr) {
  if (g_context) Fn()->DestroyContext(&g_context, nullptr);
  g_context = nullptr;
  ffxCreateBackendDX12Desc backend{};
  backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
  backend.device = device;
  ffxCreateContextDescFrameGenerationVersion version{};
  version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
  version.version = FFX_FRAMEGENERATION_VERSION;
  version.header.pNext = &backend.header;
  ffxCreateContextDescFrameGeneration d{};
  d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
  d.header.pNext = &version.header;
  d.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | (hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0);
  d.displaySize = {w, h};
  d.maxRenderSize = {std::max(w, 3840u), std::max(h, 2160u)};
  d.backBufferFormat = ffxApiGetSurfaceFormatDX12(format);
  const ffxReturnCode_t rc = Fn()->CreateContext(&g_context, &d.header, nullptr);
  if (rc != FFX_API_RETURN_OK) {
    REXGPU_WARN("FSR frame generation: not usable here ({})", uint32_t(rc));
    g_context = nullptr;
    return false;
  }
  ffxQueryGetProviderVersion used{};
  used.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
  const bool named = Fn()->Query(&g_context, &used.header) == FFX_API_RETURN_OK && used.versionName;
  g_context_w = w;
  g_context_h = h;
  g_context_hdr = hdr;
  g_context_format = format;
  REXGPU_WARN("FSR frame generation: version {} ready for {}x{}{}", named ? used.versionName : "?", w, h, hdr ? ", HDR" : "");
  return true;
}

// `picture` should be without the HUD. The library also takes both, but then its picture is a copy of the last frame.
bool AmdMake(ID3D12GraphicsCommandList* list, const FrameGenFrame& f, ID3D12Resource* picture, ID3D12Resource* out, bool hdr) {
  const D3D12_RESOURCE_DESC desc = picture->GetDesc();
  if (!g_context || g_context_w != desc.Width || g_context_h != desc.Height || g_context_hdr != hdr || g_context_format != desc.Format) {
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !AmdCreate(device.Get(), uint32_t(desc.Width), desc.Height, desc.Format, hdr)) return false;
  }
  ++g_ffx_frame;
  const auto check = [](const char* what, ffxReturnCode_t rc) {
    if (rc == FFX_API_RETURN_OK) return true;
    REXGPU_WARN("FSR frame generation: {} failed ({})", what, uint32_t(rc));
    return false;
  };
  ffxDispatchDescFrameGenerationPrepareV2 p{};
  p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
  p.frameID = g_ffx_frame;
  p.commandList = list;
  p.renderSize = {f.in.render_w, f.in.render_h};
  p.jitterOffset = {f.in.jitter_x, f.in.jitter_y};
  p.motionVectorScale = {1.0f, 1.0f};
  p.frameTimeDelta = f.milliseconds;
  p.reset = f.reset;
  p.cameraNear = f.in.near_plane;
  p.cameraFar = f.in.far_plane;
  p.cameraFovAngleVertical = f.in.fov_y;
  p.viewSpaceToMetersFactor = 0.01f;
  p.depth = ffxApiGetResourceDX12(f.depth.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
  p.motionVectors = ffxApiGetResourceDX12(f.motion.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
  std::memcpy(p.cameraPosition, f.in.position, sizeof p.cameraPosition);
  std::memcpy(p.cameraUp, f.in.up, sizeof p.cameraUp);
  std::memcpy(p.cameraRight, f.in.right, sizeof p.cameraRight);
  std::memcpy(p.cameraForward, f.in.forward, sizeof p.cameraForward);
  if (!check("preparing a frame", Fn()->Dispatch(&g_context, &p.header))) return false;
  const FfxApiRect2D all{0, 0, int32_t(desc.Width), int32_t(desc.Height)};
  ffxConfigureDescFrameGeneration c{};
  c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
  c.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
  c.frameGenerationEnabled = true;
  c.generationRect = all;
  c.frameID = g_ffx_frame;
  if (!check("configuring", Fn()->Configure(&g_context, &c.header))) return false;
  ffxDispatchDescFrameGeneration d{};
  d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
  d.commandList = list;
  d.presentColor = ffxApiGetResourceDX12(picture, FFX_API_RESOURCE_STATE_COMPUTE_READ);
  d.outputs[0] = ffxApiGetResourceDX12(out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
  d.numGeneratedFrames = 1;
  d.reset = f.reset;
  d.backbufferTransferFunction = hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
  d.minMaxLuminance[0] = 0.0f;
  d.minMaxLuminance[1] = 1000.0f;
  d.generationRect = all;
  d.frameID = g_ffx_frame;
  return check("a picture", Fn()->Dispatch(&g_context, &d.header));
}
bool AmdStart(ID3D12Device* device) { return FsrInit(device) && Fn(); }
#else
bool AmdMake(ID3D12GraphicsCommandList*, const FrameGenFrame&, ID3D12Resource*, ID3D12Resource*, bool) { return false; }
bool AmdStart(ID3D12Device*) { return false; }
#endif

}  // namespace

bool FrameGenActive() { return g_maker.load(std::memory_order_relaxed) != kNone; }

void FrameGenPrepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, const FrameGenInput& in) {
  std::unique_lock lock(g_mu);
  if (!FrameGenActive()) return;
  // One frame at a time: the pictures for the last one have to be ordered first. A window that shows nothing must not
  // hold the game up for long.
  if (!g_turn.wait_for(lock, std::chrono::milliseconds(50), [] { return g_shown == g_prepared; })) {
    g_missed = true;
    return;
  }
  FrameGenFrame& s = g_frames[(g_prepared + 1) % kFrames];
  if (!CameraFrom(in.view_projection, in.previous_view_projection, in.translation, &s.camera)) {
    g_missed = true;
    return;
  }
  const D3D12_RESOURCE_DESC d = in.depth->GetDesc(), m = in.motion->GetDesc();
  const auto differs = [](const ComPtr<ID3D12Resource>& r, const D3D12_RESOURCE_DESC& w) {
    return !r || r->GetDesc().Width != w.Width || r->GetDesc().Height != w.Height;
  };
  if (differs(s.depth, d) || differs(s.motion, m)) {
    s.depth = Like(device, in.depth, DXGI_FORMAT_R32_FLOAT);
    s.motion = Like(device, in.motion, DXGI_FORMAT_R16G16_FLOAT);
    if (!s.depth || !s.motion) {
      g_maker = kNone;
      return;
    }
  }
  const D3D12_RESOURCE_STATES both = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  D3D12_RESOURCE_BARRIER b[4] = {
      To(in.depth, both, D3D12_RESOURCE_STATE_COPY_SOURCE),
      To(in.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
      To(s.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
      To(s.motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
  list->ResourceBarrier(4, b);
  list->CopyResource(s.depth.Get(), in.depth);
  list->CopyResource(s.motion.Get(), in.motion);
  for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
  list->ResourceBarrier(4, b);
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  s.milliseconds = std::clamp(std::chrono::duration<float, std::milli>(now - last).count(), 1.0f, 100.0f);
  last = now;
  s.in = in;
  std::memcpy(s.view_projection, in.view_projection, sizeof s.view_projection);
  s.reset = in.reset || g_missed;
  g_missed = false;
  s.id = ++g_prepared;
}

// ---- For the game executable (gowj_fsr.cpp) ----

// When the window is made: how many pictures can go between two frames, 0 = not wanted or not possible here.
extern "C" __declspec(dllexport) int gowj_framegen_start(ID3D12Device* device) {
  if (!REXCVAR_GET(gowj_frame_generation) || FrameGenActive()) return 0;
  if (REXCVAR_GET(gowj_frame_generation_dlss) >= 2) {
    g_most = DlssgStart(device);
    if (g_most) g_maker = kNvidia;
  }
  if (!FrameGenActive() && AmdStart(device)) {
    g_most = 1;
    g_maker = kAmd;
  }
  return FrameGenActive() ? g_most : 0;
}

extern "C" __declspec(dllexport) void gowj_framegen_stop() { g_maker = kNone; }

// The commands of the finished frame are with the graphics card.
extern "C" __declspec(dllexport) uint64_t gowj_framegen_ready() {
  std::lock_guard lock(g_mu);
  return g_ready = g_prepared;
}

// Right before a frame is shown: how many pictures go in front of it (0: no new picture of the game's world).
extern "C" __declspec(dllexport) int gowj_framegen_begin(uint64_t* id) {
  if (!FrameGenActive()) return 0;
  std::lock_guard lock(g_mu);
  if (g_ready == g_shown) {
    ++g_idle;
    return 0;
  }
  g_current = g_ready;
  *id = g_current;
  if (g_idle > 2) g_frames[g_current % kFrames].reset = true;
  g_idle = 0;
  if (g_maker != kNvidia) return 1;
  return std::min(std::clamp(REXCVAR_GET(gowj_frame_generation_dlss), 2, 4) - 1, g_most);
}

// picture and hudless in the non-pixel SRV state, out as UAV. index counts from 1.
extern "C" __declspec(dllexport) bool gowj_framegen_make(ID3D12GraphicsCommandList* list, ID3D12Resource* picture,
                                                         ID3D12Resource* hudless, ID3D12Resource* out, bool hdr, int index,
                                                         int count) {
  const FrameGenFrame& f = g_frames[g_current % kFrames];
  if (g_maker == kNvidia) {
    if (DlssgMake(list, f, picture, hudless, out, hdr, index, count)) {
      const int wanted = std::clamp(REXCVAR_GET(gowj_frame_generation_dlss), 2, 4) - 1;
      Status("DLSS frame generation " + std::to_string(count + 1) + "x" + (wanted > g_most ? " (the most this card can do)" : ""));
      return true;
    }
    ComPtr<ID3D12Device> device;
    list->GetDevice(IID_PPV_ARGS(&device));
    g_maker = AmdStart(device.Get()) ? kAmd : kNone;
    return false;
  }
  if (g_maker == kAmd && index == 1) {
    if (AmdMake(list, f, picture, out, hdr)) {
      Status("FSR frame generation 2x");
      return true;
    }
    g_maker = kNone;
    Status("Frame generation failed (see log)");
  }
  return false;
}

// All pictures for this frame are ordered: the game may hand over the next.
extern "C" __declspec(dllexport) void gowj_framegen_end() {
  {
    std::lock_guard lock(g_mu);
    g_shown = g_current;
  }
  g_turn.notify_all();
}

// The camera frame `id` was drawn with.
extern "C" __declspec(dllexport) bool gowj_framegen_camera(uint64_t id, float* view_projection) {
  const FrameGenFrame& f = g_frames[id % kFrames];
  if (f.id != id) return false;
  std::memcpy(view_projection, f.view_projection, sizeof f.view_projection);
  return true;
}

// How the pictures have to be made. Bit 0: from the frame without the HUD, which gowj_framegen_turn lays over them. Bit 1: and
// turned to the newest aim (frame warp).
extern "C" __declspec(dllexport) int gowj_framegen_turns() {
  if (!FrameGenActive()) return 0;
  return WarpWanted() ? 3 : g_maker == kAmd ? 1 : 0;
}

// Turns `color` (a picture of frame `id` without the HUD, SRV state) by `move` (null: not at all) into `out` (UAV state) and lays
// the HUD over it: everything in which `picture` differs from `plain`, the same frame without the HUD.
extern "C" __declspec(dllexport) bool gowj_framegen_turn(ID3D12GraphicsCommandList* list, uint64_t id, const float* move,
                                                         ID3D12Resource* color, ID3D12Resource* picture, ID3D12Resource* plain,
                                                         ID3D12Resource* out) {
  const FrameGenFrame& f = g_frames[id % kFrames];
  if (f.id != id) return false;
  ComPtr<ID3D12Device> device;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
  const D3D12_RESOURCE_DESC d = color->GetDesc();
  WarpFrame w;
  w.color = color;
  w.depth = f.depth.Get();
  w.output = out;
  w.width = uint32_t(d.Width);
  w.height = d.Height;
  w.depth_width = f.in.render_w;
  w.depth_height = f.in.render_h;
  w.view_projection = f.view_projection;
  w.near_plane = f.in.near_plane;
  return WarpPicture(device.Get(), list, w, move, picture, plain, id);
}

}  // namespace rex::graphics::d3d12::gowj
