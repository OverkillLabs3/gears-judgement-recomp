// DLSS 5 Neural Rendering, NGX feature 18. See gowj_neural.h.
//
// The model works on a smaller copy of the picture (at most gowj_neural_height lines) and what it changed is added
// to the full-size one, so its cost does not grow with the screen and fine detail stays the upscaler's.
// The parameter names are those the DriveClub Recomp neural bridge uses (MIT, DriveClub Recomp contributors).
#include <rex/graphics/d3d12/gowj_neural.h>

#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/d3d12/gowj_dlss.h>
#include <rex/logging.h>

#ifdef GOWJ_HAS_DLSS
#include <nvsdk_ngx.h>
#endif

REXCVAR_DEFINE_BOOL(gowj_neural, false, "gfx",
                    "DLSS 5 Neural Rendering (GeForce RTX, needs your own nvngx_dlssnr.dll next to the game)");
REXCVAR_DEFINE_INT32(gowj_neural_height, 1080, "gfx", "Neural rendering: lines the model works on (360 to 2160)");
REXCVAR_DEFINE_DOUBLE(gowj_neural_strength, 1.0, "gfx", "Neural rendering: strength, 0 to 2");
REXCVAR_DEFINE_BOOL(gowj_neural_compare, false, "gfx", "Neural rendering: only on the right half, to compare");
REXCVAR_DEFINE_INT32(gowj_neural_style, 0, "gfx", "Neural rendering: NVIDIA's own looks, style 0, 1 or 2");
REXCVAR_DEFINE_INT32(gowj_neural_preset, 0, "gfx", "Neural rendering: 0 automatic, 1 the standard model, 2 the optimised one");

namespace rex::graphics::d3d12::gowj {

bool NeuralEnabled() { return REXCVAR_GET(gowj_neural); }

#ifdef GOWJ_HAS_DLSS
namespace {

using Microsoft::WRL::ComPtr;

const char kHlsl[] = R"(
cbuffer C : register(b0) { uint2 full, work, guide; float strength; uint split; };
Texture2D<float4> a : register(t0);
Texture2D<float2> b : register(t1);
Texture2D<float> c : register(t2);
SamplerState linear_clamp : register(s0);
SamplerState point_clamp : register(s1);
RWTexture2D<float4> color : register(u0);
RWTexture2D<float2> motion : register(u1);
RWTexture2D<float> depth : register(u2);
[numthreads(8, 8, 1)]
void prepare(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= work)) return;
  float2 uv = (id.xy + 0.5) / work, step = 0.25 / float2(work);
  float3 s = 0.0;
  for (int i = 0; i < 4; ++i) s += a.SampleLevel(linear_clamp, uv + step * float2(i & 1 ? 1 : -1, i & 2 ? 1 : -1), 0).rgb;
  color[id.xy] = float4(saturate(s * 0.25), 1.0);
  motion[id.xy] = b.SampleLevel(point_clamp, uv, 0) * float2(work) / float2(guide);
  depth[id.xy] = c.SampleLevel(point_clamp, uv, 0);
}
Texture2D<float4> before : register(t0);
Texture2D<float4> after : register(t1);
[numthreads(8, 8, 1)]
void apply(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= full) || id.x < split) return;
  float2 uv = (id.xy + 0.5) / full;
  float3 change = after.SampleLevel(linear_clamp, uv, 0).rgb - before.SampleLevel(linear_clamp, uv, 0).rgb;
  color[id.xy] = float4(saturate(color[id.xy].rgb + change * strength), 1.0);
}
)";

struct {
  bool tried = false, ok = false;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> prepare, apply;
  ComPtr<ID3D12DescriptorHeap> heap;
  UINT step = 0;
  uint32_t slot = 0;
  ComPtr<ID3D12Resource> color, motion, depth, output;
  std::vector<std::pair<uint32_t, ComPtr<ID3D12Resource>>> old;  // kept some frames for lists on their way
  uint32_t width = 0, height = 0;
  int preset = 0, style = 0;  // what the feature was made with
  NVSDK_NGX_Parameter* parameters = nullptr;
  NVSDK_NGX_Handle* feature = nullptr;
  uint32_t frame = 0, made_at = 0;
  bool fresh = true;
} n;

ComPtr<ID3D12Resource> Texture(ID3D12Device* device, uint32_t w, uint32_t h, DXGI_FORMAT format) {
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = d.MipLevels = 1;
  d.Format = format;
  d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> r;
  device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&r));
  return r;
}

bool Init(ID3D12Device* device) {
  if (n.tried) return n.ok;
  n.tried = true;
  wchar_t home[1024] = {};
  const DWORD length = GetEnvironmentVariableW(L"GOWJ_HOME", home, 1024);
  std::error_code ec;
  if (!(length && length < 1024 && std::filesystem::exists(std::filesystem::path(home) / L"nvngx_dlssnr.dll", ec)) &&
      !std::filesystem::exists("nvngx_dlssnr.dll", ec)) {
    REXGPU_WARN("Neural rendering: nvngx_dlssnr.dll is not next to the game");
    return false;
  }
  if (!DlssInit(device) || NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_AllocateParameters(&n.parameters))) return false;
  D3D12_DESCRIPTOR_RANGE range[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 3}};
  D3D12_ROOT_PARAMETER p[2] = {};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  p[0].Constants = {0, 0, 8};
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
      FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&n.root))))
    return false;
  using Compile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
  HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
  const auto compile = m ? reinterpret_cast<Compile>(GetProcAddress(m, "D3DCompile")) : nullptr;
  for (auto [entry, pipeline] : {std::pair{"prepare", std::addressof(n.prepare)}, std::pair{"apply", std::addressof(n.apply)}}) {
    ComPtr<ID3DBlob> cs;
    if (!compile || FAILED(compile(kHlsl, sizeof kHlsl - 1, "gowj_neural", nullptr, nullptr, entry, "cs_5_0", 1 << 15, 0, &cs, &error))) {
      REXGPU_WARN("Neural rendering: shader failed: {}", error ? static_cast<const char*>(error->GetBufferPointer()) : "no compiler");
      return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = n.root.Get();
    d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&d, IID_PPV_ARGS(pipeline->ReleaseAndGetAddressOf())))) return false;
  }
  const D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8 * 12, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&n.heap)))) return false;
  n.step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  n.ok = true;
  return true;
}

void SetUint(const char* name, uint32_t v) { n.parameters->Set(name, v); }
void SetFloat(const char* name, float v) { n.parameters->Set(name, v); }

void Tuning() {
  SetUint("DLSSNR.Enabled", 1);
  SetUint("DLSSNR.Width", n.width);
  SetUint("DLSSNR.Height", n.height);
  SetUint("DLSSNR.Hint.Render.Preset", uint32_t(std::clamp(REXCVAR_GET(gowj_neural_preset), 0, 2)));
  SetUint("DLSSNR.Style", uint32_t(std::clamp(REXCVAR_GET(gowj_neural_style), 0, 2)));
  SetFloat("DLSSNR.Intensity", 1.0f);
  SetFloat("DLSSNR.LocalStructureStrength", 1.0f);
  SetFloat("DLSSNR.LocalToneStrength", 1.0f);
  SetFloat("DLSSNR.SkinStructureStrength", 1.0f);
  n.parameters->Set("DLSSNR.ControlMask", static_cast<ID3D12Resource*>(nullptr));
  SetUint("DLSSNR.UseAutoMask", 0);
  SetUint("DLSSNR.UICorrection", 0);
}

bool Make(ID3D12Device* device, ID3D12GraphicsCommandList* list, uint32_t w, uint32_t h) {
  for (auto t : {std::ref(n.color), std::ref(n.motion), std::ref(n.depth), std::ref(n.output)})
    if (t.get()) n.old.emplace_back(n.frame, std::move(t.get()));
  if (n.feature) NVSDK_NGX_D3D12_ReleaseFeature(n.feature);
  n.feature = nullptr;
  n.color = Texture(device, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
  n.motion = Texture(device, w, h, DXGI_FORMAT_R16G16_FLOAT);
  n.depth = Texture(device, w, h, DXGI_FORMAT_R32_FLOAT);
  n.output = Texture(device, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
  if (!n.color || !n.motion || !n.depth || !n.output) return false;
  n.width = w;
  n.height = h;
  n.preset = REXCVAR_GET(gowj_neural_preset);
  n.style = REXCVAR_GET(gowj_neural_style);
  Tuning();
  SetUint("CreationNodeMask", 1);
  SetUint("VisibilityNodeMask", 1);
  const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_CreateFeature(list, NVSDK_NGX_Feature_Reserved18, n.parameters, &n.feature);
  if (NVSDK_NGX_FAILED(r)) {
    REXGPU_WARN("Neural rendering: not usable here (0x{:08X})", uint32_t(r));
    n.feature = nullptr;
    return false;
  }
  REXGPU_WARN("Neural rendering: ready, the model works on {}x{}, model {}, style {}", w, h, n.preset, n.style + 1);
  n.made_at = n.frame;
  n.fresh = true;
  return true;
}

}  // namespace

void NeuralRecord(ID3D12Device* device, ID3D12GraphicsCommandList* list, const NeuralFrame& f) {
  if (!NeuralEnabled()) return;
  std::lock_guard ngx(NgxMutex());
  if (!Init(device)) return;
  ++n.frame;
  std::erase_if(n.old, [](const auto& o) { return n.frame - o.first > 16; });
  const uint32_t h = std::min(f.height, uint32_t(std::clamp(REXCVAR_GET(gowj_neural_height), 360, 2160)));
  const uint32_t w = (uint32_t(uint64_t(h) * f.width / f.height) + 1) & ~1u;
  if ((!n.feature || n.width != w || n.height != h || n.preset != REXCVAR_GET(gowj_neural_preset) || n.style != REXCVAR_GET(gowj_neural_style)) &&
      !Make(device, list, w, h)) {
    n.ok = false;
    return;
  }
  // Its weights are on their way to the card with this very list.
  if (n.frame - n.made_at < 8) return;

  auto view = [&](uint32_t at, ID3D12Resource* r, DXGI_FORMAT format, bool write) {
    D3D12_CPU_DESCRIPTOR_HANDLE c = n.heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += size_t(n.slot * 12 + at) * n.step;
    if (write) {
      device->CreateUnorderedAccessView(r, nullptr, nullptr, c);
    } else {
      D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
      d.Format = format;
      d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Texture2D.MipLevels = 1;
      device->CreateShaderResourceView(r, &d, c);
    }
  };
  auto barrier = [&](std::initializer_list<ID3D12Resource*> rs, bool to_read) {
    D3D12_RESOURCE_BARRIER b[4] = {};
    UINT k = 0;
    for (ID3D12Resource* r : rs) {
      b[k].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b[k].Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                         to_read ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                         to_read ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
      ++k;
    }
    list->ResourceBarrier(k, b);
  };
  auto bind = [&](ID3D12PipelineState* pipeline, uint32_t table) {
    struct { uint32_t full[2], work[2], guide[2]; float strength; uint32_t split; } c = {
        {f.width, f.height}, {n.width, n.height}, {f.render_w, f.render_h}, float(std::clamp(REXCVAR_GET(gowj_neural_strength), 0.0, 2.0)),
        REXCVAR_GET(gowj_neural_compare) ? f.width / 2 : 0};
    ID3D12DescriptorHeap* heaps[] = {n.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(n.root.Get());
    list->SetPipelineState(pipeline);
    list->SetComputeRoot32BitConstants(0, 8, &c, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE g = n.heap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += uint64_t(n.slot * 12 + table) * n.step;
    list->SetComputeRootDescriptorTable(1, g);
  };
  n.slot = (n.slot + 1) % 8;

  barrier({f.picture}, true);
  view(0, f.picture, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
  view(1, f.motion, DXGI_FORMAT_R16G16_FLOAT, false);
  view(2, f.depth, DXGI_FORMAT_R32_FLOAT, false);
  view(3, n.color.Get(), {}, true);
  view(4, n.motion.Get(), {}, true);
  view(5, n.depth.Get(), {}, true);
  bind(n.prepare.Get(), 0);
  list->Dispatch((n.width + 7) / 8, (n.height + 7) / 8, 1);
  barrier({n.color.Get(), n.motion.Get(), n.depth.Get()}, true);

  Tuning();
  n.parameters->Set("DLSSNR.Color", n.color.Get());
  n.parameters->Set("DLSSNR.Depth", n.depth.Get());
  n.parameters->Set("DLSSNR.MVec", n.motion.Get());
  n.parameters->Set("DLSSNR.Output", n.output.Get());
  SetUint("DLSSNR.DepthInverted", 1);
  SetUint("DLSSNR.Reset", f.reset || n.fresh ? 1 : 0);
  n.fresh = false;
  for (const char* part : {"Color", "Output", "Depth", "MVec"}) {
    const std::string s = std::string("DLSSNR.") + part + "Subrect";
    SetUint((s + "BaseX").c_str(), 0);
    SetUint((s + "BaseY").c_str(), 0);
    SetUint((s + "Width").c_str(), n.width);
    SetUint((s + "Height").c_str(), n.height);
  }
  SetFloat("DLSSNR.MVecScaleX", 1.0f);
  SetFloat("DLSSNR.MVecScaleY", 1.0f);
  const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_EvaluateFeature(list, n.feature, n.parameters, nullptr);
  if (NVSDK_NGX_FAILED(r)) {
    REXGPU_WARN("Neural rendering: a frame failed (0x{:08X})", uint32_t(r));
    n.ok = false;
  }
  barrier({f.picture}, false);
  if (n.ok) {
    barrier({n.output.Get()}, true);
    view(6, n.color.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, false);
    view(7, n.output.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, false);
    view(8, f.depth, DXGI_FORMAT_R32_FLOAT, false);
    view(9, f.picture, {}, true);
    view(10, n.motion.Get(), {}, true);
    view(11, n.depth.Get(), {}, true);
    bind(n.apply.Get(), 6);
    list->Dispatch((f.width + 7) / 8, (f.height + 7) / 8, 1);
    barrier({n.output.Get()}, false);
  }
  barrier({n.color.Get(), n.motion.Get(), n.depth.Get()}, false);
}

#else

void NeuralRecord(ID3D12Device*, ID3D12GraphicsCommandList*, const NeuralFrame&) {}

#endif

}  // namespace rex::graphics::d3d12::gowj
