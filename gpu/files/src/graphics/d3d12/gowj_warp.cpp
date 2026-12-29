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

REXCVAR_DEFINE_STRING(gowj_frame_warp, "off", "gfx",
                      "Turn each finished picture to where you aim by the time it is shown: off, on (NVIDIA Reflex 2 "
                      "when nvngx_latewarp.dll is next to the game, else the built-in one), own (always the built-in one)");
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
const char kHlsl[] = R"(
cbuffer C : register(b0) { row_major float4x4 forward; float2 size; };
Texture2D<float4> color : register(t0);
Texture2D<float> depth : register(t1);
SamplerState linear_clamp : register(s0);
SamplerState point_clamp : register(s1);
RWTexture2D<float4> output : register(u0);
// Where a point of the picture stands after the turn.
float2 moved(float2 uv) {
  float4 p = mul(float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.0 - depth.SampleLevel(point_clamp, uv, 0), 1.0), forward);
  return float2(p.x / p.w * 0.5 + 0.5, 0.5 - p.y / p.w * 0.5);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= uint(size.x) || id.y >= uint(size.y)) return;
  float2 uv = (id.xy + 0.5) / size, from = uv;
  // The point that ends up here: walk back by what is left of the way. Where a turn uncovers something the picture
  // does not have, the walk finds no end and the closest it came is taken.
  float2 at = uv;
  float least = 1e9;
  for (int i = 0; i < 8; ++i) {
    float2 left = uv - moved(saturate(at));
    float miss = dot(left * size, left * size);
    if (miss < least) { least = miss; from = at; }
    at += left;
  }
  // What the picture does not show is mirrored from just inside its edge.
  float2 c = 1.0 - abs(1.0 - abs(from));
  float2 p = c * size, m = floor(p - 0.5) + 0.5, f = p - m;
  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f), w12 = w1 + w2;
  float2 a = (m - 1.0) / size, b = (m + w2 / w12) / size, d = (m + 2.0) / size;
  float3 r = color.SampleLevel(linear_clamp, float2(b.x, a.y), 0).rgb * w12.x * w0.y
           + color.SampleLevel(linear_clamp, float2(a.x, b.y), 0).rgb * w0.x * w12.y
           + color.SampleLevel(linear_clamp, float2(b.x, b.y), 0).rgb * w12.x * w12.y
           + color.SampleLevel(linear_clamp, float2(d.x, b.y), 0).rgb * w3.x * w12.y
           + color.SampleLevel(linear_clamp, float2(b.x, d.y), 0).rgb * w12.x * w3.y;
  float w = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
  output[id.xy] = float4(max(r / w, 0.0), 1.0);
}
)";

struct {
  bool tried = false, ok = false;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> pipeline;
  ComPtr<ID3D12DescriptorHeap> heap;
  UINT step = 0;
  uint32_t slot = 0;
} o;

bool OwnInit(ID3D12Device* device) {
  if (o.tried) return o.ok;
  o.tried = true;
  D3D12_DESCRIPTOR_RANGE range[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2}};
  D3D12_ROOT_PARAMETER p[2] = {};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  p[0].Constants = {0, 0, 18};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p[1].DescriptorTable = {2, range};
  D3D12_STATIC_SAMPLER_DESC sampler[2] = {};
  for (UINT i = 0; i < 2; ++i) {
    sampler[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler[i].AddressU = sampler[i].AddressV = sampler[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler[i].ShaderRegister = i;
  }
  const D3D12_ROOT_SIGNATURE_DESC rd = {2, p, 2, sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob, error, cs;
  if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
      FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&o.root))))
    return false;
  using Compile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
  HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
  const auto compile = m ? reinterpret_cast<Compile>(GetProcAddress(m, "D3DCompile")) : nullptr;
  if (!compile || FAILED(compile(kHlsl, sizeof kHlsl - 1, "gowj_warp", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &cs, &error))) {
    REXGPU_WARN("Frame warp: shader failed: {}", error ? static_cast<const char*>(error->GetBufferPointer()) : "no compiler");
    return false;
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
  d.pRootSignature = o.root.Get();
  d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
  const D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8 * 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(device->CreateComputePipelineState(&d, IID_PPV_ARGS(&o.pipeline))) || FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&o.heap)))) return false;
  o.step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  o.ok = true;
  return true;
}

bool OwnRecord(ID3D12Device* device, ID3D12GraphicsCommandList* list, const WarpFrame& f, const float* move) {
  if (!OwnInit(device)) return false;
  struct { float forward[16]; float size[2]; } c;
  float back[16];
  if (!Invert(f.view_projection, back)) return false;
  Multiply(back, move, c.forward);
  Multiply(c.forward, f.view_projection, c.forward);
  c.size[0] = float(f.width);
  c.size[1] = float(f.height);
  const uint32_t slot = o.slot++ % 8;
  D3D12_CPU_DESCRIPTOR_HANDLE at = o.heap->GetCPUDescriptorHandleForHeapStart();
  at.ptr += size_t(slot) * 3 * o.step;
  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Texture2D.MipLevels = 1;
  srv.Format = f.color->GetDesc().Format;
  device->CreateShaderResourceView(f.color, &srv, at);
  at.ptr += o.step;
  srv.Format = DXGI_FORMAT_R32_FLOAT;
  device->CreateShaderResourceView(f.depth, &srv, at);
  at.ptr += o.step;
  device->CreateUnorderedAccessView(f.output, nullptr, nullptr, at);
  ID3D12DescriptorHeap* heaps[] = {o.heap.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(o.root.Get());
  list->SetPipelineState(o.pipeline.Get());
  list->SetComputeRoot32BitConstants(0, 18, &c, 0);
  D3D12_GPU_DESCRIPTOR_HANDLE table = o.heap->GetGPUDescriptorHandleForHeapStart();
  table.ptr += uint64_t(slot) * 3 * o.step;
  list->SetComputeRootDescriptorTable(1, table);
  list->Dispatch((f.width + 7) / 8, (f.height + 7) / 8, 1);
  return true;
}

}  // namespace

extern "C" __declspec(dllexport) void gowj_connect_aim(bool (*aim)(const float*, float*)) { g_aim = aim; }

bool WarpEnabled() { return g_aim && !FrameGenActive() && REXCVAR_GET(gowj_frame_warp) != "off"; }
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
  if (REXCVAR_GET(gowj_frame_warp) != "own" && NvidiaInit(device) && NvidiaRecord(list, f, move)) {
    g_name = "Reflex 2";
    return true;
  }
#endif
  if (!OwnRecord(device, list, f, move)) return false;
  g_name = "own";
  return true;
}

}  // namespace rex::graphics::d3d12::gowj
