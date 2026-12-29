// Temporal upscaler pass runner: camera motion vectors -> DLSS -> write back into the scene colour
// texture, all recorded as one callback in the guest command stream.
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>
#include <memory>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/d3d12/command_processor.h>
#include <rex/graphics/d3d12/deferred_command_list.h>
#include <rex/graphics/d3d12/gowj_dlss.h>
#include <rex/graphics/d3d12/gowj_framegen.h>
#include <rex/graphics/d3d12/gowj_fsr.h>
#include <rex/graphics/d3d12/gowj_warp.h>
#include <rex/graphics/d3d12/gowj_xess.h>
#include <rex/graphics/d3d12/gowj_motion.h>
#include <rex/graphics/d3d12/gowj_neural.h>
#include <rex/graphics/d3d12/gowj_temporal.h>
#include <rex/graphics/d3d12/texture_cache.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(gowj_upscaler, "auto", "gfx",
                      "Temporal upscaler: off, auto (the best one for the card), dlss, fsr (FSR 4 where the card "
                      "can run it, else FSR 3.1), fsr3 (always FSR 3.1), xess");
REXCVAR_DEFINE_INT32(gowj_mv_debug, 0, "gfx",
                     "1 = write the motion vectors into the scene colour instead of the upscaled "
                     "image (debug), 2 = bypass (copy input colour back)");

#ifdef GOWJ_DEV_TOOLS
REXCVAR_DEFINE_INT32(gowj_jitter_flip, 0, "gfx", "Test: tell the upscaler the jitter with x (1) or y (2) negated");
#endif

namespace rex::graphics::d3d12::gowj {

namespace {

using Microsoft::WRL::ComPtr;

const char kMotionHlsl[] = R"(
cbuffer C : register(b0) {
  row_major float4x4 invVP;
  row_major float4x4 prevVP;
  float3 tdelta; float pad0;
  uint2 size; uint2 pad1;
};
Texture2D<float> depthTex : register(t0);
RWTexture2D<float2> mvOut : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= size.x || id.y >= size.y) return;
  float d = depthTex[id.xy];
  float z = 1.0 - d;
  float2 ndc = float2((id.x + 0.5) / size.x * 2.0 - 1.0, 1.0 - (id.y + 0.5) / size.y * 2.0);
  float4 q = mul(float4(ndc, z, 1.0), invVP);
  float3 p = q.xyz / q.w;
  float4 cp = mul(float4(p + tdelta, 1.0), prevVP);
  float2 mv = float2(0.0, 0.0);
  if (cp.w > 1e-4) {
    float2 pn = cp.xy / cp.w;
    float2 ppx = float2((pn.x * 0.5 + 0.5) * size.x, (0.5 - pn.y * 0.5) * size.y);
    mv = ppx - (float2(id.xy) + 0.5);
  }
  mvOut[id.xy] = mv;
}
)";

const char kWritebackHlsl[] = R"(
cbuffer C : register(b0) {
  row_major float4x4 m0; row_major float4x4 m1; float3 t0; float p0;
  uint2 size; uint mode; uint p1;
};
Texture2D<float4> src : register(t0);
Texture2D<float4> with_hud : register(t1);
Texture2D<float4> without_hud : register(t2);
SamplerState linear_clamp : register(s0);
RWTexture2D<unorm float4> dst : register(u0);
// Catmull-Rom in nine bilinear taps.
float3 cubic(Texture2D<float4> t, float2 uv, float2 n) {
  float2 p = uv * n, c = floor(p - 0.5) + 0.5, f = p - c;
  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f), w12 = w1 + w2;
  float2 a = (c - 1.0) / n, b = (c + w2 / w12) / n, d = (c + 2.0) / n;
  float3 r = t.SampleLevel(linear_clamp, float2(a.x, a.y), 0).rgb * w0.x * w0.y;
  r += t.SampleLevel(linear_clamp, float2(b.x, a.y), 0).rgb * w12.x * w0.y;
  r += t.SampleLevel(linear_clamp, float2(d.x, a.y), 0).rgb * w3.x * w0.y;
  r += t.SampleLevel(linear_clamp, float2(a.x, b.y), 0).rgb * w0.x * w12.y;
  r += t.SampleLevel(linear_clamp, float2(b.x, b.y), 0).rgb * w12.x * w12.y;
  r += t.SampleLevel(linear_clamp, float2(d.x, b.y), 0).rgb * w3.x * w12.y;
  r += t.SampleLevel(linear_clamp, float2(a.x, d.y), 0).rgb * w0.x * w3.y;
  r += t.SampleLevel(linear_clamp, float2(b.x, d.y), 0).rgb * w12.x * w3.y;
  r += t.SampleLevel(linear_clamp, float2(d.x, d.y), 0).rgb * w3.x * w3.y;
  return r;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= size.x || id.y >= size.y) return;
  float3 o = saturate(src[id.xy].rgb);
  // The game's film grain, taken out of its final pass, at the size of the screen.
  uint2 q = id.xy + uint2(1664525, 22695477) * uint(t0.y);
  uint h = (q.x * 73856093u) ^ (q.y * 19349663u);
  h = (h ^ (h >> 16)) * 0x45d9f3bu;
  h = (h ^ (h >> 16)) * 0x45d9f3bu;
  h ^= h >> 16;
  float n = float(h & 0xFFFF) / 65535.0 - 0.5;
  o += n * t0.x * (1.0 - o) * (1.0 - o);
  o = saturate(o);
  if (mode == 1) {
    // The HUD: where the two pictures differ. What it did to the game's own picture is done to the upscaled one:
    // a dark panel takes a share of the light away, a bright one a share of the darkness. That is exact for black and
    // white at any transparency, and nothing of the game's own picture, which jitters, shines through. Text and solid
    // panels are taken as they are.
    float2 uv = (id.xy + 0.5) / size, n = t0.zz * float2(1.0, 0.0) + float2(0.0, p0), px = 1.0 / n;
    float3 near = 0.0;
    [unroll] for (int i = 0; i < 5; ++i) {
      float2 at = uv + px * float2(i == 1 ? 1 : i == 2 ? -1 : 0, i == 3 ? 1 : i == 4 ? -1 : 0);
      near = max(near, abs(with_hud.SampleLevel(linear_clamp, at, 0).rgb - without_hud.SampleLevel(linear_clamp, at, 0).rgb));
    }
    if (max(near.r, max(near.g, near.b)) > 0.0015) {
      float3 w = saturate(cubic(with_hud, uv, n)), b = saturate(cubic(without_hud, uv, n));
      float m = max(near.r, max(near.g, near.b));
      float3 dark = o * w / max(b, 0.004), bright = 1.0 - (1.0 - o) * (1.0 - w) / max(1.0 - b, 0.004);
      o = lerp(saturate(lerp(dark, bright, step(b, w))), w, smoothstep(0.25, 0.5, m));
    }
  }
  dst[id.xy] = float4(o, 1.0);
}
)";

const char kInputHlsl[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<unorm float4> dst : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) { dst[id.xy] = float4(src[id.xy].rgb, 1.0); }
)";
// The nearest depth around each pixel, so that the soft edge of a thing moves with it in the frame warp.
const char kNearHlsl[] = R"(
cbuffer C : register(b0) { row_major float4x4 m0; row_major float4x4 m1; float3 t0; float p0; uint2 size; };
Texture2D<float> src : register(t0);
RWTexture2D<float> dst : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  float d = 0.0;
  for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x) d = max(d, src[clamp(int2(id.xy) + int2(x, y), 0, int2(size) - 1)]);
  dst[id.xy] = d;
}
)";
const char kCopyHlsl[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) { dst[id.xy] = src[id.xy]; }
)";

struct Job {
  ComPtr<ID3D12Resource> color, depth;
  ComPtr<ID3D12Resource> hud;  // the picture with the HUD, when colour is without it
  float inv_vp[16], prev_vp[16], tdelta[3];
  uint32_t rw, rh, ow, oh;
  float jx, jy;
  float tell_x = 1.0f, tell_y = 1.0f;
  bool reset;
  int quality;
  bool hdr;
  int debug;
  int backend = 0;  // 0 DLSS, 1 FSR, 2 XeSS, 3 none (the picture already has its size)
  float vp[16] = {}, position[3] = {};
  ID3D12Resource* warped = nullptr;  // owned by g.warped
  ID3D12Resource* near_depth = nullptr;
  ID3D12Resource* plain = nullptr;  // owned by g.plain: the final picture without the HUD, for frame generation
  D3D12_GPU_DESCRIPTOR_HANDLE table_wb_warped = {}, table_copy = {}, table_near = {}, table_plain = {}, table_plain_warped = {};
  int fsr_major = 3;
  float cam_near = 10.0f, cam_far = 8000.0f, fov_y = 0.9f;
  D3D12_GPU_DESCRIPTOR_HANDLE table_mv, table_wb, table_in;
  ID3D12Resource* input = nullptr;  // owned by g.input: the picture to upscale in plain RGBA
  ID3D12Resource* mv = nullptr;   // owned by g_mv
  MotionPass* moving = nullptr;
  ID3D12Resource* out = nullptr;     // owned by g.out
  ID3D12Resource* final_ = nullptr;  // owned by g.final_: what the presenter shows
  float grain = 0.0f;
  uint32_t seed = 0;
  uint64_t submission = 0;
};

struct Gpu {
  bool tried = false, ok = false;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12RootSignature> rs;
  ComPtr<ID3D12PipelineState> pso_mv, pso_wb, pso_in, pso_copy, pso_near;
  ComPtr<ID3D12DescriptorHeap> heap;
  UINT inc = 0;
  bool keep_alpha = false;
  ComPtr<ID3D12Resource> mv, out, final_, input, warped, near_depth, plain;
  uint32_t mv_w = 0, mv_h = 0, out_w = 0, out_h = 0;
  D3D12_RESOURCE_STATES mv_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  D3D12_RESOURCE_STATES out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  uint32_t slice = 0;
  std::vector<std::unique_ptr<Job>> jobs;
  std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> graveyard;
  ComPtr<ID3D12Resource> depth_tex;
  uint32_t last_frame = 0;
  bool dlss_failed = false, xess_failed = false, fsr_failed = false;
  uint32_t vendor = 0;
};
Gpu g;
constexpr uint32_t kSlices = 8;
constexpr uint32_t kPerSlice = 32;

typedef HRESULT(WINAPI* PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
                                     LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

ComPtr<ID3D12PipelineState> MakePso(ID3D12Device* dev, ID3D12RootSignature* rs, const char* src,
                                    const char* name, const D3D_SHADER_MACRO* defs) {
  static PFN_Compile compile = [] {
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    return m ? reinterpret_cast<PFN_Compile>(GetProcAddress(m, "D3DCompile")) : nullptr;
  }();
  if (!compile) {
    REXGPU_WARN("GOWJ: d3dcompiler_47.dll not found");
    return nullptr;
  }
  ComPtr<ID3DBlob> blob, err;
  if (FAILED(compile(src, std::strlen(src), name, defs, nullptr, "main", "cs_5_0", 1 << 15, 0,
                     &blob, &err))) {
    REXGPU_WARN("GOWJ: shader {} failed: {}", name,
                err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
    return nullptr;
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
  d.pRootSignature = rs;
  d.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
  ComPtr<ID3D12PipelineState> pso;
  if (FAILED(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)))) {
    REXGPU_WARN("GOWJ: PSO {} failed", name);
    return nullptr;
  }
  return pso;
}

bool InitGpu(D3D12CommandProcessor& cp) {
  if (g.tried) return g.ok;
  g.tried = true;
  g.device = cp.GetD3D12Provider().GetDevice();
  ID3D12Device* dev = g.device.Get();

  D3D12_FEATURE_DATA_D3D12_OPTIONS opt = {};
  dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opt, sizeof opt);
  D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {DXGI_FORMAT_R10G10B10A2_UNORM};
  dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs);
  g.keep_alpha = (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) &&
                 (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
  REXGPU_WARN("GOWJ upscale: R10G10B10A2 typed UAV load={} store={} (alpha preserved: {})",
              (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0,
              (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0, g.keep_alpha);

  D3D12_DESCRIPTOR_RANGE ranges[2] = {};
  ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  ranges[0].NumDescriptors = 3;
  ranges[0].BaseShaderRegister = 0;
  ranges[0].OffsetInDescriptorsFromTableStart = 0;
  ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  ranges[1].NumDescriptors = 1;
  ranges[1].BaseShaderRegister = 0;
  ranges[1].OffsetInDescriptorsFromTableStart = 3;
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants.ShaderRegister = 0;
  params[0].Constants.Num32BitValues = 40;
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[1].DescriptorTable.NumDescriptorRanges = 2;
  params[1].DescriptorTable.pDescriptorRanges = ranges;
  params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC rsd = {};
  rsd.NumParameters = 2;
  rsd.pParameters = params;
  D3D12_STATIC_SAMPLER_DESC sampler = {};
  sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  rsd.NumStaticSamplers = 1;
  rsd.pStaticSamplers = &sampler;
  ComPtr<ID3DBlob> rsblob, rserr;
  if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsblob, &rserr)) ||
      FAILED(dev->CreateRootSignature(0, rsblob->GetBufferPointer(), rsblob->GetBufferSize(),
                                      IID_PPV_ARGS(&g.rs)))) {
    REXGPU_WARN("GOWJ upscale: root signature failed");
    return false;
  }
  g.pso_mv = MakePso(dev, g.rs.Get(), kMotionHlsl, "gowj_motion", nullptr);
  D3D_SHADER_MACRO defs[] = {{"KEEP_ALPHA", "1"}, {nullptr, nullptr}};
  (void)defs;
  g.pso_wb = MakePso(dev, g.rs.Get(), kWritebackHlsl, "gowj_writeback", nullptr);  // alpha = 1: a fresh image
  g.pso_in = MakePso(dev, g.rs.Get(), kInputHlsl, "gowj_input", nullptr);
  g.pso_copy = MakePso(dev, g.rs.Get(), kCopyHlsl, "gowj_copy", nullptr);
  g.pso_near = MakePso(dev, g.rs.Get(), kNearHlsl, "gowj_near", nullptr);
  if (!g.pso_mv || !g.pso_wb || !g.pso_in || !g.pso_copy || !g.pso_near) return false;

  D3D12_DESCRIPTOR_HEAP_DESC hd = {};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = kSlices * kPerSlice;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.heap)))) return false;
  g.inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  g.ok = true;
  REXGPU_WARN("GOWJ upscale: GPU objects ready");
  return true;
}

ComPtr<ID3D12Resource> MakeTex(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                               D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = fmt;
  d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (fmt == DXGI_FORMAT_R16G16_FLOAT) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ComPtr<ID3D12Resource> r;
  if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                          IID_PPV_ARGS(&r))))
    return nullptr;
  return r;
}

void Barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a,
             D3D12_RESOURCE_STATES b) {
  if (a == b) return;
  D3D12_RESOURCE_BARRIER br = {};
  br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  br.Transition.pResource = r;
  br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  br.Transition.StateBefore = a;
  br.Transition.StateAfter = b;
  l->ResourceBarrier(1, &br);
}

bool Invert4x4(const double m[16], double out[16]) {
  double inv[16];
  inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
           m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
  inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] -
           m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
  inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
           m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
  inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] -
            m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
  inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
           m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
  inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
           m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
  inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
           m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
  inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
            m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
  inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
           m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
  inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
           m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
  inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
            m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
  inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
            m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
  inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
           m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
  inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
           m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
  inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
            m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
  inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] +
            m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
  double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
  if (std::fabs(det) < 1e-30) return false;
  det = 1.0 / det;
  for (int i = 0; i < 16; ++i) out[i] = inv[i] * det;
  return true;
}

void RunJob(ID3D12GraphicsCommandList* list, void* user) {
  Job& j = *static_cast<Job*>(user);
  const D3D12_RESOURCE_STATES kSrv =
      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  ID3D12DescriptorHeap* heaps[1] = {g.heap.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(g.rs.Get());

  uint32_t consts[40] = {};
  std::memcpy(consts, j.inv_vp, 64);
  std::memcpy(consts + 16, j.prev_vp, 64);
  std::memcpy(consts + 32, j.tdelta, 12);
  // layout: invVP 0..15, prevVP 16..31, tdelta 32..34, pad 35, size 36..37
  consts[36] = j.rw;
  consts[37] = j.rh;

  Barrier(list, j.input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  list->SetComputeRoot32BitConstants(0, 40, consts, 0);
  if (j.near_depth) {
    Barrier(list, j.near_depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetPipelineState(g.pso_near.Get());
    list->SetComputeRootDescriptorTable(1, j.table_near);
    list->Dispatch((j.rw + 7) / 8, (j.rh + 7) / 8, 1);
    Barrier(list, j.near_depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }
  list->SetPipelineState(g.pso_in.Get());
  list->SetComputeRootDescriptorTable(1, j.table_in);
  list->Dispatch((j.rw + 7) / 8, (j.rh + 7) / 8, 1);
  Barrier(list, j.input, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

  // 1. Camera motion vectors.
  Barrier(list, j.mv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  list->SetPipelineState(g.pso_mv.Get());
  list->SetComputeRoot32BitConstants(0, 40, consts, 0);
  list->SetComputeRootDescriptorTable(1, j.table_mv);
  list->Dispatch((j.rw + 7) / 8, (j.rh + 7) / 8, 1);
  if (j.moving) {
    // The things that moved by themselves are drawn over it.
    Barrier(list, j.mv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET);
    MotionRecord(list, j.moving);
    Barrier(list, j.mv, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  } else {
    Barrier(list, j.mv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }

  bool have_out = false;
  if (j.debug != 1 && j.debug != 2) {
    // 2. The temporal upscaler (DLSS or FSR).
    if (j.backend == 1) {
      FsrEval e;
      e.color = j.input;
      e.depth = j.depth.Get();
      e.motion = j.mv;
      e.output = j.out;
      e.render_w = j.rw;
      e.render_h = j.rh;
      e.out_w = j.ow;
      e.out_h = j.oh;
      e.jitter_x = j.jx * j.tell_x;
      e.jitter_y = j.jy * j.tell_y;
      e.reset = j.reset;
      e.camera_near = j.cam_near;
      e.camera_far = j.cam_far;
      e.fov_y = j.fov_y;
      e.wanted_major = j.fsr_major;
      have_out = FsrEvaluate(list, e);
      if (!have_out) g.fsr_failed = true;
    } else if (j.backend == 2) {
      XessEval e;
      e.color = j.input;
      e.depth = j.depth.Get();
      e.motion = j.mv;
      e.output = j.out;
      e.render_w = j.rw;
      e.render_h = j.rh;
      e.out_w = j.ow;
      e.out_h = j.oh;
      e.jitter_x = j.jx * j.tell_x;
      e.jitter_y = j.jy * j.tell_y;
      e.reset = j.reset;
      e.quality = j.quality;
      have_out = XessEvaluate(list, e);
      if (!have_out) g.xess_failed = true;
    } else if (j.backend == 3) {
      list->SetPipelineState(g.pso_copy.Get());
      list->SetComputeRootDescriptorTable(1, j.table_copy);
      list->Dispatch((j.ow + 7) / 8, (j.oh + 7) / 8, 1);
      have_out = true;
    } else {
      DlssEval e;
      e.color = j.input;
      e.depth = j.depth.Get();
      e.motion = j.mv;
      e.output = j.out;
      e.render_w = j.rw;
      e.render_h = j.rh;
      e.out_w = j.ow;
      e.out_h = j.oh;
      e.jitter_x = j.jx * j.tell_x;
      e.jitter_y = j.jy * j.tell_y;
      e.reset = j.reset;
      e.hdr = j.hdr;
      e.quality = j.quality;
      have_out = DlssEvaluate(list, e);
      if (!have_out) g.dlss_failed = true;
    }
  }
  if (have_out && NeuralEnabled()) {
    NeuralFrame f;
    f.picture = j.out;
    f.depth = j.depth.Get();
    f.motion = j.mv;
    f.width = j.ow;
    f.height = j.oh;
    f.render_w = j.rw;
    f.render_h = j.rh;
    f.reset = j.reset;
    NeuralRecord(g.device.Get(), list, f);
  }
  if (have_out && FrameGenActive()) {
    FrameGenInput in;
    in.depth = j.depth.Get();
    in.motion = j.mv;
    in.render_w = j.rw;
    in.render_h = j.rh;
    in.jitter_x = j.jx;
    in.jitter_y = j.jy;
    in.near_plane = j.cam_near;
    in.far_plane = j.cam_far;
    in.fov_y = j.fov_y;
    in.reset = j.reset;
    in.view_projection = j.vp;
    in.previous_view_projection = j.prev_vp;
    in.translation = j.tdelta;
    for (int i = 0; i < 3; ++i) {
      in.right[i] = j.vp[i * 4];
      in.up[i] = j.vp[i * 4 + 1];
      in.forward[i] = j.vp[i * 4 + 3];
      in.position[i] = j.position[i];
    }
    for (float* v : {in.right, in.up}) {
      const float n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
      for (int i = 0; i < 3 && n > 0; ++i) v[i] /= n;
    }
    FrameGenPrepare(g.device.Get(), list, in);
  }
  // Frame warp, at the last moment: the aim is read now.
  bool warped = false;
  if (have_out && j.warped && j.near_depth) {
    Barrier(list, j.out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    WarpFrame w;
    w.color = j.out;
    w.depth = j.near_depth;
    w.output = j.warped;
    w.width = j.ow;
    w.height = j.oh;
    w.depth_width = j.rw;
    w.depth_height = j.rh;
    w.view_projection = j.vp;
    w.near_plane = j.cam_near;
    warped = WarpRecord(g.device.Get(), list, w);
    Barrier(list, j.out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  // The upscaler (NGX / FidelityFX) rebinds its own heaps and root signature.
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(g.rs.Get());

  if (have_out) {
    // 3. Convert the upscaler's output into the image the presenter shows (R10G10B10A2).
    ID3D12Resource* shown = warped ? j.warped : j.out;
    Barrier(list, shown, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(list, j.final_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetPipelineState(g.pso_wb.Get());
    uint32_t wb[40] = {};
    wb[36] = j.ow;
    wb[37] = j.oh;
    const float more[4] = {j.grain, float(j.seed), float(j.rw), float(j.rh)};
    std::memcpy(wb + 32, more, sizeof more);
    wb[38] = j.hud ? 1 : 0;
    list->SetComputeRoot32BitConstants(0, 40, wb, 0);
    list->SetComputeRootDescriptorTable(1, warped ? j.table_wb_warped : j.table_wb);
    list->Dispatch((j.ow + 7) / 8, (j.oh + 7) / 8, 1);
    Barrier(list, j.final_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (j.plain) {
      wb[38] = 0;
      Barrier(list, j.plain, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->SetComputeRoot32BitConstants(0, 40, wb, 0);
      // Turned like the picture with the HUD: HDR takes every difference between the two for the HUD.
      list->SetComputeRootDescriptorTable(1, warped ? j.table_plain_warped : j.table_plain);
      list->Dispatch((j.ow + 7) / 8, (j.oh + 7) / 8, 1);
      Barrier(list, j.plain, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    Barrier(list, shown, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
}

}  // namespace

bool InvertMatrix(const double m[16], double out[16]) { return Invert4x4(m, out); }

// 0 = off, 1 = DLSS, 2 = FSR 3.1, 3 = the newest FSR for the card, 4 = XeSS.
static int SelectedBackend() {
  const std::string& u = REXCVAR_GET(gowj_upscaler);
  if (u == "off") return 0;
  if (u == "dlss") return g.dlss_failed ? 3 : 1;
  if (u == "fsr3") return 2;
  if (u == "fsr" || u == "fsr4") return 3;
  if (u == "xess") return g.xess_failed ? 3 : 4;
  // The best one for the card: DLSS on GeForce RTX, XeSS on Intel, FSR everywhere else.
  if (u == "auto") return !g.dlss_failed && g.vendor == 0x10DE ? 1 : !g.xess_failed && g.vendor == 0x8086 ? 4 : 3;
  return 0;
}

int SelectedUpscaler() { return SelectedBackend(); }

std::atomic<bool> g_want_plain{false};
bool WantPlain() { return FrameGenActive() || g_want_plain.load(std::memory_order_relaxed); }

bool UpscaleEnabled() { return SelectedBackend() != 0 || WarpEnabled() || FrameGenActive() || NeuralEnabled(); }

// The game resolves depth more than once per frame. Only the copy with the size of the scene is wanted.
void NoteDepthTexture(ID3D12Resource* depth) {
  if (!depth || g.depth_tex) return;
  const D3D12_RESOURCE_DESC d = depth->GetDesc();
  const FrameState& st = State();
  if (d.Width == uint64_t(st.scene_w) * st.scale_x && d.Height == st.scene_h * st.scale_y) g.depth_tex = depth;
}

// The scaling ratio picks the DLSS mode: the render size is whatever the game was set to draw at.
static int ModeFromRatio(double r) {
  if (r >= 0.95) return 5;  // DLAA / native
  if (r >= 0.62) return 2;  // quality
  if (r >= 0.55) return 1;  // balanced
  if (r >= 0.42) return 0;  // performance
  return 3;                 // ultra performance
}

static bool TargetSize(uint32_t* w, uint32_t* h) {
  static uint32_t tw = 0, th = 0;
  static bool read = false;
  if (!read) {
    read = true;
    char b[16]{};
    if (GetEnvironmentVariableA("GOWJ_TARGET_W", b, sizeof b)) tw = uint32_t(std::atoi(b));
    if (GetEnvironmentVariableA("GOWJ_TARGET_H", b, sizeof b)) th = uint32_t(std::atoi(b));
  }
  *w = tw;
  *h = th;
  return tw >= 640 && th >= 360;
}

bool UpscaleFinal(D3D12CommandProcessor& cp, ID3D12Resource* color, ID3D12Resource* without_hud, uint32_t mapping, uint32_t in_w, uint32_t in_h,
                  FinalImage& result) {
  FrameState& st = State();
  if (in_w >= 1024 && in_h >= 432) {
    st.shown_w = in_w / std::max(st.scale_x, 1u);
    st.shown_h = in_h / std::max(st.scale_y, 1u);
  }
  // Retire finished jobs and graveyard entries.
  for (size_t i = 0; i < g.jobs.size();) {
    if (cp.GetCompletedSubmission() >= g.jobs[i]->submission)
      g.jobs.erase(g.jobs.begin() + i);
    else
      ++i;
  }
  for (size_t i = 0; i < g.graveyard.size();) {
    if (cp.GetCompletedSubmission() >= g.graveyard[i].first)
      g.graveyard.erase(g.graveyard.begin() + i);
    else
      ++i;
  }
  // This frame's depth; the next frame starts with none.
  ComPtr<ID3D12Resource> frame_depth = std::move(g.depth_tex);
  g.depth_tex.Reset();
  if (!UpscaleEnabled()) return false;
  if (!g.vendor) {
    const LUID luid = cp.GetD3D12Provider().GetDevice()->GetAdapterLuid();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc = {};
    g.vendor = 1;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) && SUCCEEDED(adapter->GetDesc1(&desc)))
      g.vendor = desc.VendorId;
  }
  if (g.fsr_failed && (SelectedBackend() == 2 || SelectedBackend() == 3)) {
    SetUpscaleStatus("Upscaler: failed (see log)");
    return false;
  }
  const SceneCamera& cam = st.ended_camera;
  const SceneCamera& prev = st.ended_prev_camera;
  // No scene this frame (menus, movies, loading): the guest frame is shown unchanged.
  if (!frame_depth || !cam.valid || !prev.valid) return false;
  if (st.last_upscaled_frame == st.ended_frame) return false;  // once per frame
  uint32_t tw = 0, th = 0;
  if (!TargetSize(&tw, &th)) return false;
  if (!InitGpu(cp)) return false;

  D3D12_RESOURCE_DESC cd = color->GetDesc();
  switch (cd.Format) {
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      break;
    default: {
      static int bad = 0;
      if (bad++ < 3)
        REXGPU_WARN("GOWJ upscale: skipping, the frame has an unsupported format (dxgi {})", uint32_t(cd.Format));
      return false;
    }
  }
  D3D12_RESOURCE_DESC dd = frame_depth->GetDesc();
  {
    static int logged = 0;
    if (logged++ < 3)
      REXGPU_WARN("GOWJ upscale: frame colour {}x{} (active {}x{}) dxgi={}; depth {}x{} dxgi={}", uint32_t(cd.Width),
                  cd.Height, in_w, in_h, uint32_t(cd.Format), uint32_t(dd.Width), dd.Height, uint32_t(dd.Format));
  }
  if (dd.Width != in_w || dd.Height != in_h) {
    static int skipped = 0;
    if (skipped++ < 3)
      REXGPU_WARN("GOWJ upscale: skipping, depth {}x{} does not match the frame {}x{}", uint32_t(dd.Width), dd.Height,
                  in_w, in_h);
    return false;
  }

  // One that does not run on this card hands over to FSR, which runs on every one.
  int backend_sel = SelectedBackend();  // 0: nothing to upscale, only the warp
  if (backend_sel == 1 && !DlssInit(g.device.Get())) {
    g.dlss_failed = true;
    backend_sel = SelectedBackend();
  }
  if (backend_sel == 4 && !XessInit(g.device.Get())) {
    g.xess_failed = true;
    backend_sel = SelectedBackend();
  }
  if (backend_sel == 2 || backend_sel == 3) {
    if (!FsrInit(g.device.Get())) {
      g.fsr_failed = true;
      SetUpscaleStatus("FSR: unavailable (amd_fidelityfx_loader_dx12.dll / upscaler DLL missing)");
      return false;
    }
  }

  // Output: the screen size at the frame's aspect ratio (never below the frame itself).
  uint32_t oh = backend_sel ? std::max(th, in_h) : in_h;
  uint32_t ow = uint32_t(std::lround(double(oh) * in_w / in_h));
  if (ow > tw && tw >= in_w) {
    ow = tw;
    oh = uint32_t(std::lround(double(ow) * in_h / in_w));
  }
  ow = std::max(ow, in_w);
  oh = std::max(oh, in_h);
  const uint32_t rw = in_w, rh = in_h;
  CaptureFinalIfRequested(cp, color);
  if (without_hud) CaptureFinalIfRequested(cp, without_hud, "nohud");

  // (Re)create the motion-vector, upscaler-output and final images.
  if (!g.mv || g.mv_w != rw || g.mv_h != rh) {
    if (g.mv) g.graveyard.emplace_back(cp.GetCurrentSubmission(), g.mv);
    if (g.input) g.graveyard.emplace_back(cp.GetCurrentSubmission(), g.input);
    g.input = MakeTex(g.device.Get(), rw, rh, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.mv = MakeTex(g.device.Get(), rw, rh, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.mv_w = rw;
    g.mv_h = rh;
  }
  if (!g.out || g.out_w != ow || g.out_h != oh) {
    if (g.out) g.graveyard.emplace_back(cp.GetCurrentSubmission(), g.out);
    if (g.final_) g.graveyard.emplace_back(cp.GetCurrentSubmission(), g.final_);
    g.out = MakeTex(g.device.Get(), ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.final_ = MakeTex(g.device.Get(), ow, oh, DXGI_FORMAT_R10G10B10A2_UNORM,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.out_w = ow;
    g.out_h = oh;
  }
  if (!g.mv || !g.out || !g.final_ || !g.input) return false;
  if (WarpEnabled() && (!g.warped || g.warped->GetDesc().Width != ow || g.warped->GetDesc().Height != oh)) {
    if (g.warped) g.graveyard.emplace_back(cp.GetCurrentSubmission(), g.warped);
    g.warped = MakeTex(g.device.Get(), ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  if (WantPlain() && (!g.plain || g.plain->GetDesc().Width != ow || g.plain->GetDesc().Height != oh)) {
    if (g.plain) g.graveyard.emplace_back(cp.GetCurrentSubmission(), g.plain);
    g.plain = MakeTex(g.device.Get(), ow, oh, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }
  if (WarpEnabled() && (!g.near_depth || g.near_depth->GetDesc().Width != rw || g.near_depth->GetDesc().Height != rh)) {
    if (g.near_depth) g.graveyard.emplace_back(cp.GetCurrentSubmission(), g.near_depth);
    g.near_depth = MakeTex(g.device.Get(), rw, rh, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }

  auto job = std::make_unique<Job>();
  job->color = without_hud ? without_hud : color;
  if (without_hud) job->hud = color;
  job->depth = frame_depth;
  job->rw = rw;
  job->rh = rh;
  st.upscale_ratio = backend_sel ? float(oh) / float(rh) : 1.0f;
  st.sharper_mips = uint32_t(std::clamp(4.0f * std::log2(st.upscale_ratio) + 0.5f, 0.0f, 15.0f));
  job->ow = ow;
  job->oh = oh;
  job->mv = g.mv.Get();
  job->input = g.input.Get();
  job->out = g.out.Get();
  job->final_ = g.final_.Get();
  const int mode = ModeFromRatio(double(rh) / double(oh));
  job->quality = mode;
  job->backend = backend_sel == 1 ? 0 : backend_sel == 4 ? 2 : backend_sel == 0 ? 3 : 1;
  if (WarpEnabled()) {
    job->warped = g.warped.Get();
    job->near_depth = g.near_depth.Get();
  }
  if (WantPlain()) job->plain = g.plain.Get();
  std::memcpy(job->vp, cam.c, sizeof job->vp);
  for (int i = 0; i < 3; ++i) job->position[i] = -cam.c[5][i];
  job->fsr_major = backend_sel == 2 ? 3 : 0;
  {
    const float f = cam.c[2][1] > 1e-3f ? cam.c[2][1] : 2.0f;  // world-z scale of clip.y
    job->fov_y = 2.0f * std::atan(1.0f / f);
    const float a = std::fabs(cam.c[0][3]) > 1e-6f ? cam.c[0][2] / cam.c[0][3] : 1.0f;
    const float b = -(cam.c[3][2] - a * cam.c[3][3]);
    if (b > 0.0f && a > 0.5f && a < 1.0f) {
      job->cam_near = b / a;
      job->cam_far = job->cam_near * a / (1.0f - a);
    }
  }
  job->hdr = false;
  job->grain = st.ended_grain;
  job->seed = st.ended_frame & 0xFFF;
  {
    static bool logged = false;
    if (!logged && st.ended_grain != 0.0f) {
      logged = true;
      REXGPU_WARN("GOWJ upscale: film grain {:.4f} is added after upscaling", st.ended_grain);
    }
  }
  job->debug = 0;
  // The frame was jittered only if earlier swaps went through the upscaler; otherwise this is the
  // first frame of a run and the history has to start over.
  float jp[2] = {0.0f, 0.0f};
  if (st.ended_jittered) JitterPixelsForFrame(st.ended_frame, jp);
  job->jx = jp[0];
  job->jy = jp[1];
#ifdef GOWJ_DEV_TOOLS
  if (const int flip = REXCVAR_GET(gowj_jitter_flip)) {
    if (flip & 1) job->tell_x = -1.0f;
    if (flip & 2) job->tell_y = -1.0f;
  }
#endif
  job->reset = !st.ended_jittered || (st.ended_frame - g.last_frame) > 3;
  g.last_frame = st.ended_frame;

  double cur[16], prv[16], inv[16];
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      cur[r * 4 + c] = cam.c[r][c];
      prv[r * 4 + c] = prev.c[r][c];
    }
  if (!Invert4x4(cur, inv)) return false;
  for (int i = 0; i < 16; ++i) {
    job->inv_vp[i] = float(inv[i]);
    job->prev_vp[i] = float(prv[i]);
  }
  // The matrix is relative to the camera: c5 (the engine's PreViewTranslation) carries where the camera stands.
  for (int k = 0; k < 3; ++k) job->tdelta[k] = prev.c[5][k] - cam.c[5][k];
  float td = std::sqrt(job->tdelta[0] * job->tdelta[0] + job->tdelta[1] * job->tdelta[1] +
                       job->tdelta[2] * job->tdelta[2]);
  if (td > 5000.0f) job->reset = true;  // teleport / camera cut

  job->moving = MotionPrepare(cp, job->mv, job->depth.Get(), rw, rh, job->jx, job->jy);

  // Descriptors (this job's slice of the ring).
  uint32_t slice = (g.slice++) % kSlices;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
  cpu.ptr += size_t(slice) * kPerSlice * g.inc;
  gpu.ptr += uint64_t(slice) * kPerSlice * g.inc;
  auto srv = [&](ID3D12Resource* r, DXGI_FORMAT f, uint32_t idx, uint32_t map = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = f;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = map;
    d.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
    h.ptr += size_t(idx) * g.inc;
    g.device->CreateShaderResourceView(r, &d, h);
  };
  auto uav = [&](ID3D12Resource* r, DXGI_FORMAT f, uint32_t idx) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
    d.Format = f;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
    h.ptr += size_t(idx) * g.inc;
    g.device->CreateUnorderedAccessView(r, nullptr, &d, h);
  };
  srv(job->depth.Get(), DXGI_FORMAT_R32_FLOAT, 0);
  for (uint32_t i : {1u, 2u}) srv(job->depth.Get(), DXGI_FORMAT_R32_FLOAT, i);
  uav(job->mv, DXGI_FORMAT_R16G16_FLOAT, 3);
  srv(job->out, DXGI_FORMAT_R16G16B16A16_FLOAT, 4);
  const DXGI_FORMAT frame_format = cd.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS  ? DXGI_FORMAT_R10G10B10A2_UNORM
                                   : cd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM
                                   : cd.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                                                : cd.Format;
  srv(job->hud ? job->hud.Get() : job->color.Get(), frame_format, 5, mapping);
  srv(job->color.Get(), frame_format, 6, mapping);
  uav(job->final_, DXGI_FORMAT_R10G10B10A2_UNORM, 7);
  for (uint32_t i : {8u, 9u, 10u}) srv(job->color.Get(), frame_format, i, mapping);
  uav(job->input, DXGI_FORMAT_R8G8B8A8_UNORM, 11);
  srv(job->warped ? job->warped : job->out, DXGI_FORMAT_R16G16B16A16_FLOAT, 12);
  srv(job->hud ? job->hud.Get() : job->color.Get(), frame_format, 13, mapping);
  srv(job->color.Get(), frame_format, 14, mapping);
  uav(job->final_, DXGI_FORMAT_R10G10B10A2_UNORM, 15);
  for (uint32_t i : {16u, 17u, 18u}) srv(job->input, DXGI_FORMAT_R8G8B8A8_UNORM, i);
  uav(job->out, DXGI_FORMAT_R16G16B16A16_FLOAT, 19);
  if (job->near_depth) {
    for (uint32_t i : {20u, 21u, 22u}) srv(job->depth.Get(), DXGI_FORMAT_R32_FLOAT, i);
    uav(job->near_depth, DXGI_FORMAT_R32_FLOAT, 23);
  }
  job->table_mv = gpu;
  job->table_wb = gpu;
  job->table_in = gpu;
  job->table_in.ptr += 8ull * g.inc;
  job->table_wb_warped = gpu;
  job->table_wb_warped.ptr += 12ull * g.inc;
  if (job->plain) {
    srv(job->out, DXGI_FORMAT_R16G16B16A16_FLOAT, 24);
    srv(job->color.Get(), frame_format, 25, mapping);
    srv(job->color.Get(), frame_format, 26, mapping);
    uav(job->plain, DXGI_FORMAT_R10G10B10A2_UNORM, 27);
    srv(job->warped ? job->warped : job->out, DXGI_FORMAT_R16G16B16A16_FLOAT, 28);
    srv(job->color.Get(), frame_format, 29, mapping);
    srv(job->color.Get(), frame_format, 30, mapping);
    uav(job->plain, DXGI_FORMAT_R10G10B10A2_UNORM, 31);
  }
  job->table_plain_warped = gpu;
  job->table_plain_warped.ptr += 28ull * g.inc;
  job->table_plain = gpu;
  job->table_plain.ptr += 24ull * g.inc;
  job->table_copy = gpu;
  job->table_copy.ptr += 16ull * g.inc;
  job->table_near = gpu;
  job->table_near.ptr += 20ull * g.inc;
  job->table_wb.ptr += 4ull * g.inc;

  {
    static const char* kNames[] = {"Performance", "Balanced", "Quality", "Performance", "Ultra Quality", "Native"};
    char buf[160];
    const std::string name = job->backend == 0   ? mode == 5 ? "DLAA" : "DLSS"
                             : job->backend == 2 ? "XeSS"
                                                 : "FSR " + std::string(*FsrProviderName() ? FsrProviderName() : "...");
    std::snprintf(buf, sizeof buf, "%s %s: render %ux%u, output %ux%u", name.c_str(), kNames[mode], rw, rh, ow, oh);
    SetUpscaleStatus(backend_sel ? buf : "");
  }
  job->submission = cp.GetCurrentSubmission();
  st.last_upscaled_frame = st.ended_frame;
  st.jitter_next = backend_sel != 0;
  cp.SubmitBarriers();
  cp.GetDeferredCommandList().Callback(&RunJob, job.get());
  CaptureMotionIfRequested(cp, job->mv);
  cp.InvalidateBindingsAfterExternalCommands();
  result.resource = g.final_.Get();
  result.w = ow;
  result.h = oh;
  g.jobs.push_back(std::move(job));
  return true;
}

extern "C" __declspec(dllexport) void gowj_want_picture_without_hud(bool want) { g_want_plain.store(want, std::memory_order_relaxed); }

// For the game executable: the last upscaled picture without its HUD if it has this size, else null.
extern "C" __declspec(dllexport) ID3D12Resource* gowj_picture_without_hud(uint32_t width, uint32_t height) {
  return g.plain && g.out_w == width && g.out_h == height && State().last_upscaled_frame + 2 >= State().ended_frame ? g.plain.Get() : nullptr;
}

}  // namespace rex::graphics::d3d12::gowj
