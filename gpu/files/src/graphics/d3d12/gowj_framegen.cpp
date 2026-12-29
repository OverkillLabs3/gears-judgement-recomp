// Frame generation through the FidelityFX API. See gowj_framegen.h.
#include <rex/graphics/d3d12/gowj_framegen.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>

#include <rex/cvar.h>
#include <rex/graphics/d3d12/gowj_fsr.h>
#include <rex/logging.h>

#ifdef GOWJ_HAS_FFX
#define _WINDOWS 1
#include <dxgi1_6.h>
#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <ffx_api_types.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>
#endif

REXCVAR_DEFINE_BOOL(gowj_frame_generation, false, "gfx",
                    "FSR frame generation: a made-up picture between every two of the game's. Takes effect at the next "
                    "start. The frame warp is off meanwhile.");
#ifdef GOWJ_DEV_TOOLS
REXCVAR_DEFINE_INT32(gowj_framegen_debug, 0, "gfx", "Test: 1 show only made-up pictures, 2 AMD's debug view");
#endif

namespace rex::graphics::d3d12::gowj {

#ifdef GOWJ_HAS_FFX
namespace {

std::mutex g_mu;
ID3D12Device* g_device = nullptr;
ffxContext g_chain = nullptr, g_context = nullptr;
IDXGISwapChain4* g_made = nullptr;  // lives as long as the window
uint32_t g_display_w = 0, g_display_h = 0, g_context_w = 0, g_context_h = 0;
DXGI_FORMAT g_format = DXGI_FORMAT_UNKNOWN;
// One thread prepares a frame while it records the game's commands, another presents it. The library follows the
// states of its images in the order it is called, so the calls have to alternate: prepare, present, prepare.
uint64_t g_prepared = 0;        // recorded
uint64_t g_ready = 0;           // sent to the card, may be presented
uint64_t g_shown = 0;           // presented
uint64_t g_configured = 0;      // being presented
std::condition_variable g_turn;
bool g_failed = false;

ffxFunctions* Fn() { return static_cast<ffxFunctions*>(FfxFunctions()); }

ffxReturnCode_t Generate(ffxDispatchDescFrameGeneration* params, void* context) {
  return Fn()->Dispatch(static_cast<ffxContext*>(context), &params->header);
}

void Message(uint32_t type, const wchar_t* text) {
  char b[512];
  size_t n = 0;
  wcstombs_s(&n, b, sizeof b, text, _TRUNCATE);
  REXGPU_WARN("Frame generation {}: {}", type, b);
}

// The versions the library has for this card, newest first.
struct Version { uint64_t id; int major; };
int Versions(uint64_t type, const char* what, ID3D12Device* device, Version out[8]) {
  uint64_t count = 8, ids[8]{};
  const char* names[8]{};
  ffxQueryDescGetVersions q{};
  q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
  q.createDescType = type;
  q.device = device;
  q.outputCount = &count;
  q.versionIds = ids;
  q.versionNames = names;
  if (Fn()->Query(nullptr, &q.header) != FFX_API_RETURN_OK) return 0;
  const int n = int(std::min<uint64_t>(count, 8));
  for (int i = 0; i < n; ++i) {
    REXGPU_WARN("Frame generation: {} version {}", what, names[i] ? names[i] : "?");
    out[i] = {ids[i], names[i] ? names[i][0] - '0' : 0};
  }
  return n;
}
uint64_t g_generator = 0;  // the version the pictures are made with

bool Create() {
  if (g_context) Fn()->DestroyContext(&g_context, nullptr);
  g_context = nullptr;
  ffxCreateBackendDX12Desc backend{};
  backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
  backend.device = g_device;
  ffxCreateContextDescFrameGenerationVersion version{};
  version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
  version.version = FFX_FRAMEGENERATION_VERSION;
  version.header.pNext = &backend.header;
  ffxOverrideVersion use{};
  if (g_generator) {
    use.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    use.versionId = g_generator;
    backend.header.pNext = &use.header;
  }
  ffxCreateContextDescFrameGeneration d{};
  d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
  d.header.pNext = &version.header;
  d.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
  d.displaySize = {g_display_w, g_display_h};
  d.maxRenderSize = {std::max(g_display_w, 3840u), std::max(g_display_h, 2160u)};
  d.backBufferFormat = ffxApiGetSurfaceFormatDX12(g_format);
  const ffxReturnCode_t rc = Fn()->CreateContext(&g_context, &d.header, nullptr);
  if (rc != FFX_API_RETURN_OK) {
    REXGPU_WARN("Frame generation: not usable here ({})", uint32_t(rc));
    g_context = nullptr;
    g_failed = true;
    return false;
  }
  g_context_w = g_display_w;
  g_context_h = g_display_h;
  REXGPU_WARN("Frame generation: ready for {}x{}", g_display_w, g_display_h);
  return true;
}

}  // namespace

bool FrameGenActive() { return g_chain != nullptr && !g_failed; }

void FrameGenPrepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, const FrameGenInput& in) {
  std::unique_lock lock(g_mu);
  if (!FrameGenActive() || !g_context) return;
  // The last one is still to be presented. A window that shows nothing must not hold the game up for long.
  if (!g_turn.wait_for(lock, std::chrono::milliseconds(30), [] { return g_shown == g_prepared; })) return;
  g_device = device;
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  const float ms = std::clamp(std::chrono::duration<float, std::milli>(now - last).count(), 1.0f, 100.0f);
  last = now;
  ffxDispatchDescFrameGenerationPrepareV2 d{};
  d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
  d.frameID = ++g_prepared;
  d.commandList = list;
  d.renderSize = {in.render_w, in.render_h};
  d.jitterOffset = {in.jitter_x, in.jitter_y};
  d.motionVectorScale = {1.0f, 1.0f};
  d.frameTimeDelta = ms;
  d.reset = in.reset;
  d.cameraNear = in.near_plane;
  d.cameraFar = in.far_plane;
  d.cameraFovAngleVertical = in.fov_y;
  d.viewSpaceToMetersFactor = 0.01f;
  d.depth = ffxApiGetResourceDX12(in.depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
  d.motionVectors = ffxApiGetResourceDX12(in.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
  std::memcpy(d.cameraPosition, in.position, sizeof d.cameraPosition);
  std::memcpy(d.cameraUp, in.up, sizeof d.cameraUp);
  std::memcpy(d.cameraRight, in.right, sizeof d.cameraRight);
  std::memcpy(d.cameraForward, in.forward, sizeof d.cameraForward);
  const ffxReturnCode_t rc = Fn()->Dispatch(&g_context, &d.header);
  if (rc != FFX_API_RETURN_OK) {
    REXGPU_WARN("Frame generation: preparing a frame failed ({})", uint32_t(rc));
    g_failed = true;
  }
}

// For the game executable, in place of the factory's CreateSwapChainForHwnd: makes AMD's swap chain.
extern "C" __declspec(dllexport) bool gowj_framegen_create(IDXGIFactory2* factory, ID3D12CommandQueue* queue, HWND window,
                                                            const DXGI_SWAP_CHAIN_DESC1* desc, IDXGISwapChain1** chain) {
  if (!REXCVAR_GET(gowj_frame_generation) || !queue || g_chain) return false;
  ID3D12Device* device = nullptr;
  if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))) return false;
  const bool loaded = FsrInit(device);
  // The swap chain and the generator have to be of the same generation.
  Version generators[8], chains[8];
  ffxOverrideVersion use{};
  if (loaded && Fn()) {
    const int g = Versions(FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, "generator", device, generators);
    const int c = Versions(FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12, "swap chain", device, chains);
    for (int i = 0; i < g && !use.versionId; ++i)
      for (int k = 0; k < c && !use.versionId; ++k)
        if (generators[i].major == chains[k].major) {
          use.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
          use.versionId = chains[k].id;
          g_generator = generators[i].id;
        }
  }
  device->Release();
  if (!loaded || !Fn()) return false;
  IDXGISwapChain4* made = nullptr;
  DXGI_SWAP_CHAIN_DESC1 d1 = *desc;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC full{};
  full.Windowed = TRUE;
  ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 d{};
  d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
  ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version{};
  version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
  version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
  d.header.pNext = &version.header;
  if (use.versionId) version.header.pNext = &use.header;
  d.swapchain = &made;
  d.hwnd = window;
  d.desc = &d1;
  d.fullscreenDesc = &full;
  d.dxgiFactory = factory;
  d.gameQueue = queue;
  const ffxReturnCode_t rc = Fn()->CreateContext(&g_chain, &d.header, nullptr);
  if (rc != FFX_API_RETURN_OK || !made) {
    REXGPU_WARN("Frame generation: no swap chain ({})", uint32_t(rc));
    g_chain = nullptr;
    return false;
  }
  *chain = made;
  g_made = made;
  REXGPU_WARN("Frame generation: AMD's swap chain is in place");
  return true;
}

// The commands of the finished frame are with the graphics card.
extern "C" __declspec(dllexport) void gowj_framegen_ready() {
  std::lock_guard lock(g_mu);
  g_ready = g_prepared;
}

// Right after the present.
extern "C" __declspec(dllexport) void gowj_framegen_presented() {
  {
    std::lock_guard lock(g_mu);
    g_shown = g_configured;
  }
  g_turn.notify_all();
}

// Right before the game's picture is presented. hudless: the back buffer without the HUD, or null.
extern "C" __declspec(dllexport) void gowj_framegen_present(IDXGISwapChain* chain, ID3D12Resource* hudless) {
  if (!FrameGenActive()) return;
  DXGI_SWAP_CHAIN_DESC sd{};
  if (FAILED(chain->GetDesc(&sd))) return;
  std::lock_guard lock(g_mu);
  g_display_w = sd.BufferDesc.Width;
  g_display_h = sd.BufferDesc.Height;
  g_format = sd.BufferDesc.Format;
  // AMD's swap chain wants to be configured before it shows anything, the game's first menus included.
  if (!g_device && FAILED(chain->GetDevice(IID_PPV_ARGS(&g_device)))) return;
  if ((!g_context || g_context_w != g_display_w || g_context_h != g_display_h) && !Create()) return;
  ffxConfigureDescFrameGeneration c{};
  c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
  c.swapChain = g_made;
#ifdef GOWJ_DEV_TOOLS
  static bool said = false;
  if (!said) {
    said = true;
    REXGPU_WARN("Frame generation: presented object {} made object {}", static_cast<void*>(chain), static_cast<void*>(g_made));
  }
#endif
  c.frameGenerationCallback = &Generate;
  c.frameGenerationCallbackUserContext = &g_context;
  // Only a new picture of the game's world gets a companion.
  c.frameGenerationEnabled = g_ready != g_shown;
  if (hudless) c.HUDLessColor = ffxApiGetResourceDX12(hudless, FFX_API_RESOURCE_STATE_COMPUTE_READ);
  c.generationRect = {0, 0, int32_t(g_display_w), int32_t(g_display_h)};
  c.frameID = g_ready;
#ifdef GOWJ_DEV_TOOLS
  c.onlyPresentGenerated = REXCVAR_GET(gowj_framegen_debug) == 1;
  if (REXCVAR_GET(gowj_framegen_debug) == 2) c.flags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;
#endif
  g_configured = g_ready;
  const ffxReturnCode_t rc = Fn()->Configure(&g_context, &c.header);
  if (rc != FFX_API_RETURN_OK) {
    REXGPU_WARN("Frame generation: configuring failed ({})", uint32_t(rc));
    g_failed = true;
  }
}

#else

bool FrameGenActive() { return false; }
void FrameGenPrepare(ID3D12Device*, ID3D12GraphicsCommandList*, const FrameGenInput&) {}

#endif

}  // namespace rex::graphics::d3d12::gowj
