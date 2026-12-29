// Frame warp. The camera of the moment comes from the game executable (gowj_aim.cpp). NVIDIA's Reflex 2 Frame Warp
// does the work when the player has put nvngx_latewarp.dll next to the game, else a shader of our own, on any card.
// Parameter names of the NVIDIA feature: github.com/chasmlol/reflex2-framewarp-reshade (MIT).
#include <rex/graphics/d3d12/gowj_warp.h>

#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include <rex/cvar.h>
#include <rex/graphics/d3d12/gowj_dlss.h>
#include <rex/graphics/d3d12/gowj_framegen.h>
#include <rex/logging.h>

#ifdef GOWJ_HAS_DLSS
#include <nvsdk_ngx.h>
#endif

REXCVAR_DEFINE_STRING(gowj_frame_warp_test, "off", "gfx",
                      "Not finished, near things wobble. Turn each finished picture to where you aim by the time it is shown: off, on (every card), nvidia "
                      "(Reflex 2 Frame Warp with your own nvngx_latewarp.dll, not for the pictures of frame generation)");
#ifdef GOWJ_DEV_TOOLS
REXCVAR_DEFINE_DOUBLE(gowj_warp_test, 0.0, "gfx", "Test: turn every picture by this many degrees");
#endif

namespace rex::graphics::d3d12::gowj {

namespace {

using Microsoft::WRL::ComPtr;

bool (*g_aim)(const float*, float*) = nullptr;
const char* g_name = "";

// Row-major 4x4, row vectors: a then b.
void Multiply(const float* a, const float* b, float* out) {
  float r[16];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += double(a[i * 4 + k]) * b[k * 4 + j];
      r[i * 4 + j] = float(s);
    }
  std::memcpy(out, r, sizeof r);
}

bool Invert(const float* m, float* out) {
  double a[4][8];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? m[i * 4 + j] : i == j - 4 ? 1.0 : 0.0;
  for (int c = 0; c < 4; ++c) {
    int p = c;
    for (int i = c + 1; i < 4; ++i)
      if (std::fabs(a[i][c]) > std::fabs(a[p][c])) p = i;
    if (std::fabs(a[p][c]) < 1e-12) return false;
    for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[p][j]);
    const double d = a[c][c];
    for (int j = 0; j < 8; ++j) a[c][j] /= d;
    for (int i = 0; i < 4; ++i) {
      if (i == c) continue;
      const double f = a[i][c];
      for (int j = 0; j < 8; ++j) a[i][j] -= f * a[c][j];
    }
  }
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) out[i * 4 + j] = float(a[i][j + 4]);
  return true;
}

// ---- NVIDIA Reflex 2 Frame Warp, NGX feature 15 -------------------------------------------------
#ifdef GOWJ_HAS_DLSS
struct {
  bool tried = false, ok = false;
  NVSDK_NGX_Parameter* parameters = nullptr;
  NVSDK_NGX_Handle* feature = nullptr;
  uint32_t width = 0, height = 0, id = 0;
  float matrices[4][16] = {};  // read through pointers during the call
} n;

bool NvidiaInit(ID3D12Device* device) {
  if (n.tried) return n.ok;
  n.tried = true;
  wchar_t home[1024] = {};
  const DWORD length = GetEnvironmentVariableW(L"GOWJ_HOME", home, 1024);
  std::error_code ec;
  const bool there = (length && length < 1024 && std::filesystem::exists(std::filesystem::path(home) / L"nvngx_latewarp.dll", ec)) ||
                     std::filesystem::exists("nvngx_latewarp.dll", ec);
  std::lock_guard ngx(NgxMutex());
  if (!there || !DlssInit(device)) return false;
  n.ok = NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_AllocateParameters(&n.parameters));
  return n.ok;
}

void Area(const char* key, uint32_t w, uint32_t h) {
  char name[96];
  auto set = [&](const char* part, uint32_t v) {
    std::snprintf(name, sizeof name, "%s.Subrect.%s", key, part);
    n.parameters->Set(name, v);
  };
  set("Base.X", 0);
  set("Base.Y", 0);
  set("Width", w);
  set("Height", h);
}

bool NvidiaRecord(ID3D12GraphicsCommandList* list, const WarpFrame& f, const float* move) {
  std::lock_guard ngx(NgxMutex());
  NVSDK_NGX_Parameter* p = n.parameters;
  if (!n.feature || n.width != f.width || n.height != f.height) {
    if (n.feature) NVSDK_NGX_D3D12_ReleaseFeature(n.feature);
    n.feature = nullptr;
    p->Set("Latewarp.Output.Width", f.width);
    p->Set("Latewarp.Output.Height", f.height);
    const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_CreateFeature(list, NVSDK_NGX_Feature_Reserved15, p, &n.feature);
    if (NVSDK_NGX_FAILED(r)) {
      REXGPU_WARN("Frame warp: Reflex 2 is not usable here (0x{:08X}), using the built-in one", uint32_t(r));
      n.feature = nullptr;
      n.ok = false;
      return false;
    }
    n.width = f.width;
    n.height = f.height;
    REXGPU_WARN("Frame warp: Reflex 2 ready for {}x{}", f.width, f.height);
  }
  // World to view is the turn, view to clip the camera of the picture. The depth is inverted: z' = w - z.
  static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  std::memcpy(n.matrices[0], move, 64);
  std::memcpy(n.matrices[1], f.view_projection, 64);
  for (int i = 0; i < 4; ++i) n.matrices[1][i * 4 + 2] = f.view_projection[i * 4 + 3] - f.view_projection[i * 4 + 2];
  std::memcpy(n.matrices[2], identity, 64);
  std::memcpy(n.matrices[3], n.matrices[1], 64);
  p->Set("Latewarp.Backbuffer", static_cast<ID3D12Resource*>(nullptr));
  p->Set("Latewarp.HudlessColor", f.color);
  p->Set("Latewarp.UIColorAlpha", static_cast<ID3D12Resource*>(nullptr));
  p->Set("Depth", f.depth);
  p->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
  p->Set("Latewarp.NoWarpMask", static_cast<ID3D12Resource*>(nullptr));
  p->Set("Output", f.output);
  Area("Latewarp.HudlessColor", f.width, f.height);
  Area("Latewarp.Depth", f.depth_width, f.depth_height);
  Area("Latewarp.Output", f.width, f.height);
  Area("Latewarp.Backbuffer", f.width, f.height);
  Area("Latewarp.UIColorAlpha", f.width, f.height);
  Area("Latewarp.NoWarpMask", 0, 0);
  p->Set("Latewarp.MatrixBuffer", static_cast<void*>(nullptr));
  p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(n.matrices[0]));
  p->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(n.matrices[1]));
  p->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(n.matrices[2]));
  p->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(n.matrices[3]));
  p->Set("Latewarp.DepthInverted", 1u);
  p->Set("Latewarp.EvalFlags", 0u);
  p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
  p->Set("Latewarp.IsRenderedFrame", 0u);
  p->Set("Latewarp.FrameID", ++n.id);
  const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_EvaluateFeature(list, n.feature, p, nullptr);
  if (NVSDK_NGX_FAILED(r)) {
    REXGPU_WARN("Frame warp: Reflex 2 failed (0x{:08X}), using the built-in one", uint32_t(r));
    n.ok = false;
    return false;
  }
  return true;
}
#endif

// ---- The built-in one ---------------------------------------------------------------------------
// The scenery turns about the eye. What is close, first of all the player's own character and weapon, stays where the game
// drew it: the camera swings around the character, so it hardly moves on the screen. Between the two the picture stretches
// over a wide band. Nothing gets uncovered that way, so nothing has to be made up.
const char kCommon[] = R"(
cbuffer C : register(b0) { row_major float4x4 to_source; float2 size; float close; uint what; };  // what: 1 turn, 2 lay the HUD over
Texture2D<float4> color : register(t0);
Texture2D<float> depth : register(t1);   // 0 = far away
Texture2D<float> hold : register(t2);
Texture2D<float4> picture : register(t3);
Texture2D<float4> plain : register(t4);
SamplerState linear_clamp : register(s0);
SamplerState point_clamp : register(s1);
)";
// One value for every 16 x 16 pixels of 4K: 1 where something close is in or beside it.
const char kHold[] = R"(
RWTexture2D<float> output : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  float2 cells; output.GetDimensions(cells.x, cells.y);
  float nearest = 0.0;
  for (int y = 0; y < 6; ++y)
    for (int x = 0; x < 6; ++x)
      nearest = max(nearest, depth.SampleLevel(point_clamp, (float2(id.xy) + (float2(x, y) - 2.5) / 2.0 + 0.5) / cells, 0));
  output[id.xy] = smoothstep(close * 0.72, close, nearest);
}
)";
const char kSoft[] = R"(
RWTexture2D<float> output : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  float2 cells; output.GetDimensions(cells.x, cells.y);
  float sum = 0.0, all = 0.0;
  for (int y = -9; y <= 9; ++y)
    for (int x = -9; x <= 9; ++x) {
      float w = max(0.0, 10.0 - length(float2(x, y)));
      sum += w * hold.SampleLevel(linear_clamp, (float2(id.xy) + float2(x, y) + 0.5) / cells, 0);
      all += w;
    }
  output[id.xy] = saturate(sum / all * 1.6 - 0.1);
}
)";
// Where the HUD is, once for every frame of the game.
const char kMask[] = R"(
RWTexture2D<unorm float> output : register(u0);
// Whatever the finished picture has that the one without the HUD has not. Both went through the same steps, but dark places
// differ by up to 0.08 (measured in HDR) and others by 0.02.
float differs(int2 at) {
  float3 with = picture[at].rgb, without = plain[at].rgb, difference = abs(with - without), lighter = max(with, without);
  float least = lerp(0.09, 0.025, smoothstep(0.12, 0.3, max(lighter.r, max(lighter.g, lighter.b))));
  return smoothstep(least, least + 0.04, max(difference.r, max(difference.g, difference.b)));
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= uint(size.x) || id.y >= uint(size.y)) return;
  float hud = differs(id.xy);
  // One pixel wide lines are unrest at hard edges. The strokes of the HUD are wider.
  float beside = 0.0;
  for (int v = -1; v <= 1; ++v)
    for (int u = -1; u <= 1; ++u) beside += differs(clamp(int2(id.xy) + int2(u, v), 0, int2(size) - 1));
  hud *= smoothstep(3.2, 4.4, beside);
  // A dark panel in front of something dark differs no more than that, but evenly over an area, and the unrest does not.
  float3 around = 0.0;
  for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x) {
      int2 at = clamp(int2(id.xy) + int2(x, y) * 2, 0, int2(size) - 1);
      around += picture[at].rgb - plain[at].rgb;
    }
  around = abs(around) / 9.0;
  hud = max(hud, smoothstep(0.03, 0.05, max(around.r, max(around.g, around.b))));
  output[id.xy] = hud;
}
)";
const char kTurn[] = R"(
RWTexture2D<float4> output : register(u0);
float3 sharp(float2 uv) {  // Catmull-Rom in five samples
  float2 p = uv * size, m = floor(p - 0.5) + 0.5, f = p - m;
  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f), w12 = w1 + w2;
  float2 a = (m - 1.0) / size, b = (m + w2 / w12) / size, d = (m + 2.0) / size;
  float3 r = color.SampleLevel(linear_clamp, float2(b.x, a.y), 0).rgb * w12.x * w0.y
           + color.SampleLevel(linear_clamp, float2(a.x, b.y), 0).rgb * w0.x * w12.y
           + color.SampleLevel(linear_clamp, float2(b.x, b.y), 0).rgb * w12.x * w12.y
           + color.SampleLevel(linear_clamp, float2(d.x, b.y), 0).rgb * w3.x * w12.y
           + color.SampleLevel(linear_clamp, float2(b.x, d.y), 0).rgb * w12.x * w3.y;
  return max(r / (w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y), 0.0);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= uint(size.x) || id.y >= uint(size.y)) return;
  float3 seen;
  if (what & 1) {
    float2 uv = (id.xy + 0.5) / size;
    float4 p = mul(float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.0, 1.0), to_source);
    float2 from = uv + (float2(p.x / p.w * 0.5 + 0.5, 0.5 - p.y / p.w * 0.5) - uv) * (1.0 - hold.SampleLevel(linear_clamp, uv, 0));
    seen = sharp(1.0 - abs(1.0 - abs(from)));  // mirrored just inside the edge
  } else {
    seen = color[id.xy].rgb;
  }
  if (what & 2) {
    seen = lerp(seen, picture[id.xy].rgb, plain[id.xy].r);  // here `plain` is the mask
  }
  output[id.xy] = float4(seen, 1.0);
}
)";

struct {
  bool tried = false, ok = false;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> hold, soft, mask, turn;
  ComPtr<ID3D12DescriptorHeap> heap;
  ComPtr<ID3D12Resource> cells[2], hud;
  uint64_t prepared = 0;  // the frame both are made for
  UINT step = 0;
  uint32_t slot = 0;
} o;
constexpr UINT kSets = 48, kViews = 6;  // sets of five textures and one target

bool OwnInit(ID3D12Device* device) {
  if (o.tried) return o.ok;
  o.tried = true;
  D3D12_DESCRIPTOR_RANGE range[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 5}};
  D3D12_ROOT_PARAMETER p[2] = {};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  p[0].Constants = {0, 0, 20};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p[1].DescriptorTable = {2, range};
  D3D12_STATIC_SAMPLER_DESC sampler[2] = {};
  for (UINT i = 0; i < 2; ++i) {
    sampler[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler[i].AddressU = sampler[i].AddressV = sampler[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler[i].ShaderRegister = i;
  }
  const D3D12_ROOT_SIGNATURE_DESC rd = {2, p, 2, sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob, error;
  if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
      FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&o.root))))
    return false;
  using Compile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
  HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
  const auto compile = m ? reinterpret_cast<Compile>(GetProcAddress(m, "D3DCompile")) : nullptr;
  if (!compile) return false;
  const auto build = [&](const char* body, ComPtr<ID3D12PipelineState>* out) {
    const std::string text = std::string(kCommon) + body;
    ComPtr<ID3DBlob> cs;
    if (FAILED(compile(text.data(), text.size(), "gowj_warp", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &cs, &error))) {
      REXGPU_WARN("Frame warp: shader failed: {}", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
      return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = o.root.Get();
    d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    return SUCCEEDED(device->CreateComputePipelineState(&d, IID_PPV_ARGS(&*out)));
  };
  if (!build(kHold, &o.hold) || !build(kSoft, &o.soft) || !build(kMask, &o.mask) || !build(kTurn, &o.turn)) return false;
  const D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSets * kViews, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&o.heap)))) return false;
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC cells = {};
  cells.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  cells.Width = 240;
  cells.Height = 135;
  cells.DepthOrArraySize = cells.MipLevels = 1;
  cells.Format = DXGI_FORMAT_R16_FLOAT;
  cells.SampleDesc.Count = 1;
  cells.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  for (auto& c : o.cells)
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cells, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&c)))) return false;
  o.step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  o.ok = true;
  return true;
}

// move: the turn (null for none). picture and plain: with and without the HUD (null: the HUD is laid over later). id: the
// frame, when it is turned several times.
bool OwnRecord(ID3D12Device* device, ID3D12GraphicsCommandList* list, const WarpFrame& f, const float* move,
               ID3D12Resource* picture = nullptr, ID3D12Resource* plain = nullptr, uint64_t id = 0) {
  if (!OwnInit(device)) return false;
  struct { float to_source[16]; float size[2]; float close; uint32_t what; } c = {};
  if (move) {
    float back[16], undo[16];
    if (!Invert(f.view_projection, back) || !Invert(move, undo)) return false;
    Multiply(back, undo, c.to_source);
    Multiply(c.to_source, f.view_projection, c.to_source);
  }
  c.size[0] = float(f.width);
  c.size[1] = float(f.height);
  c.close = f.near_plane / 300.0f;  // depth is near plane / distance; the character stands 150 to 280 units away
  c.what = (move ? 1u : 0u) | (picture && plain ? 2u : 0u);
  ID3D12DescriptorHeap* heaps[] = {o.heap.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(o.root.Get());
  list->SetComputeRoot32BitConstants(0, 20, &c, 0);
  const auto pass = [&](ID3D12PipelineState* pipeline, ID3D12Resource* hold, ID3D12Resource* out, uint32_t w, uint32_t h) {
    const uint32_t slot = o.slot++ % kSets;
    D3D12_CPU_DESCRIPTOR_HANDLE at = o.heap->GetCPUDescriptorHandleForHeapStart();
    at.ptr += size_t(slot) * kViews * o.step;
    const auto view = [&](ID3D12Resource* r, DXGI_FORMAT format) {
      D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
      srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv.Texture2D.MipLevels = 1;
      srv.Format = r && format == DXGI_FORMAT_UNKNOWN ? r->GetDesc().Format : format == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_R8G8B8A8_UNORM : format;
      device->CreateShaderResourceView(r, &srv, at);
      at.ptr += o.step;
    };
    view(f.color, DXGI_FORMAT_UNKNOWN);
    view(f.depth, DXGI_FORMAT_R32_FLOAT);
    view(hold, DXGI_FORMAT_R16_FLOAT);
    view(picture, DXGI_FORMAT_UNKNOWN);
    view(plain, DXGI_FORMAT_UNKNOWN);
    device->CreateUnorderedAccessView(out, nullptr, nullptr, at);
    D3D12_GPU_DESCRIPTOR_HANDLE table = o.heap->GetGPUDescriptorHandleForHeapStart();
    table.ptr += uint64_t(slot) * kViews * o.step;
    list->SetComputeRootDescriptorTable(1, table);
    list->SetPipelineState(pipeline);
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
  };
  const auto into = [&](ID3D12Resource* out, ID3D12PipelineState* pipeline, ID3D12Resource* hold, uint32_t w, uint32_t h) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {out, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1, &b);
    pass(pipeline, hold, out, w, h);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
  };
  if (!id || o.prepared != id) {
    o.prepared = id;
    into(o.cells[0].Get(), o.hold.Get(), nullptr, 240, 135);
    into(o.cells[1].Get(), o.soft.Get(), o.cells[0].Get(), 240, 135);
    if (picture && plain) {
      if (!o.hud || o.hud->GetDesc().Width != f.width || o.hud->GetDesc().Height != f.height) {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d = o.cells[0]->GetDesc();
        d.Width = f.width;
        d.Height = f.height;
        d.Format = DXGI_FORMAT_R8_UNORM;
        d.Alignment = 0;
        // The caller waits for the card before it changes the size of its pictures.
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(o.hud.ReleaseAndGetAddressOf())))) return false;
      }
      into(o.hud.Get(), o.mask.Get(), nullptr, f.width, f.height);
    }
  }
  if (picture && plain) plain = o.hud.Get();
  pass(o.turn.Get(), o.cells[1].Get(), f.output, f.width, f.height);
  return true;
}

}  // namespace

bool WarpPicture(ID3D12Device* device, ID3D12GraphicsCommandList* list, const WarpFrame& f, const float* move,
                 ID3D12Resource* picture, ID3D12Resource* plain, uint64_t id) {
  if (move) g_name = "On";
  return OwnRecord(device, list, f, move, picture, plain, id);
}

extern "C" __declspec(dllexport) void gowj_connect_aim(bool (*aim)(const float*, float*)) { g_aim = aim; }

static bool HaveNvidiaWarp() {
  static const bool have = [] {
    wchar_t home[1024] = {};
    const DWORD length = GetEnvironmentVariableW(L"GOWJ_HOME", home, 1024);
    std::error_code ec;
    return (length && length < 1024 && std::filesystem::exists(std::filesystem::path(home) / L"nvngx_latewarp.dll", ec)) ||
           std::filesystem::exists("nvngx_latewarp.dll", ec);
  }();
  return have;
}

bool WarpWanted() {
  return REXCVAR_GET(gowj_frame_warp_test) != "off";
}
// Frame generation turns its pictures itself, each right before it is shown (gowj_fsr.cpp of the game executable).
bool WarpEnabled() { return g_aim && !FrameGenActive() && WarpWanted(); }

const char* WarpName() { return g_name; }

bool WarpRecord(ID3D12Device* device, ID3D12GraphicsCommandList* list, const WarpFrame& f) {
  if (!WarpEnabled()) return false;
  float move[16];
  bool turned = g_aim(f.view_projection, move);
#ifdef GOWJ_DEV_TOOLS
  if (const double test = REXCVAR_GET(gowj_warp_test); test != 0.0) {
    const float a = float(test * 3.14159265 / 180.0), c = std::cos(a), s = std::sin(a);
    const float m[16] = {c, -s, 0, 0, s, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::memcpy(move, m, sizeof move);
    turned = true;
  }
#endif
  if (!turned) return false;
#ifdef GOWJ_DEV_TOOLS
  static uint32_t count = 0;
  static double sum = 0;
  sum += std::acos(std::fmin(1.0, 0.5 * (double(move[0]) + move[5] + move[10] - 1.0))) * 57.29578;
  if (++count % 200 == 0) {
    REXGPU_WARN("Frame warp: 200 pictures turned by {:.3f} degrees on average", sum / 200);
    sum = 0;
  }
#endif
#ifdef GOWJ_HAS_DLSS
  if (REXCVAR_GET(gowj_frame_warp_test) == "nvidia" && HaveNvidiaWarp() && NvidiaInit(device) && NvidiaRecord(list, f, move)) {
    g_name = "Reflex 2";
    return true;
  }
#endif
  if (!OwnRecord(device, list, f, move)) return false;
  g_name = "On";
  return true;
}

}  // namespace rex::graphics::d3d12::gowj
