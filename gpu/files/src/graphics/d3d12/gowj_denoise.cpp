// Smooths the light of path tracing. See gowj_denoise.h.
#include <rex/graphics/d3d12/gowj_denoise.h>

#ifndef GOWJ_HAS_NRD
namespace rex::graphics::d3d12::gowj {
struct Denoiser {};
std::shared_ptr<Denoiser> MakeDenoiser(ID3D12Device*, uint32_t, uint32_t, uint32_t) { return nullptr; }
void Denoise(ID3D12GraphicsCommandList*, Denoiser&, const DenoiseFrame&) {}
}  // namespace rex::graphics::d3d12::gowj
#else

#include <wrl/client.h>

#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <NRD.h>

#include <rex/logging.h>

namespace rex::graphics::d3d12::gowj {

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kDispatches = 48, kConstants = 1024;
constexpr nrd::Identifier kLight = 0;
constexpr D3D12_RESOURCE_STATES kReadable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

DXGI_FORMAT FormatOf(nrd::Format f) {
  switch (f) {
    case nrd::Format::R8_UNORM: return DXGI_FORMAT_R8_UNORM;
    case nrd::Format::R8_UINT: return DXGI_FORMAT_R8_UINT;
    case nrd::Format::RG8_UNORM: return DXGI_FORMAT_R8G8_UNORM;
    case nrd::Format::RG8_UINT: return DXGI_FORMAT_R8G8_UINT;
    case nrd::Format::RGBA8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case nrd::Format::RGBA8_SNORM: return DXGI_FORMAT_R8G8B8A8_SNORM;
    case nrd::Format::R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case nrd::Format::R16_UINT: return DXGI_FORMAT_R16_UINT;
    case nrd::Format::R16_SFLOAT: return DXGI_FORMAT_R16_FLOAT;
    case nrd::Format::RG16_SFLOAT: return DXGI_FORMAT_R16G16_FLOAT;
    case nrd::Format::RGBA16_UNORM: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case nrd::Format::RGBA16_SNORM: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case nrd::Format::RGBA16_SFLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case nrd::Format::R32_UINT: return DXGI_FORMAT_R32_UINT;
    case nrd::Format::R32_SFLOAT: return DXGI_FORMAT_R32_FLOAT;
    case nrd::Format::RG32_SFLOAT: return DXGI_FORMAT_R32G32_FLOAT;
    case nrd::Format::RGBA32_SFLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case nrd::Format::R10_G10_B10_A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case nrd::Format::R11_G11_B10_UFLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// The camera as the library wants it: a turn with a shift, and a projection. Both by columns.
float Matrices(const DenoiseCamera& c, const float shift[3], float to_view[16], float to_clip[16]) {
  const float wide = std::sqrt(Dot(c.ray_x, c.ray_x)), high = std::sqrt(Dot(c.ray_y, c.ray_y));
  float axis[3][3];
  for (int i = 0; i < 3; ++i) {
    axis[0][i] = c.ray_x[i] / wide;
    axis[1][i] = c.ray_y[i] / high;
  }
  for (int i = 0; i < 3; ++i) axis[2][i] = axis[0][(i + 1) % 3] * axis[1][(i + 2) % 3] - axis[0][(i + 2) % 3] * axis[1][(i + 1) % 3];
  if (Dot(axis[2], c.ray_0) < 0)
    for (float& v : axis[2]) v = -v;
  const float deep = Dot(axis[2], c.ray_0);  // how far one step of view depth is
  const float eye[3] = {c.eye[0] - shift[0], c.eye[1] - shift[1], c.eye[2] - shift[2]};
  for (int row = 0; row < 3; ++row) {
    for (int i = 0; i < 3; ++i) to_view[i * 4 + row] = axis[row][i];
    to_view[12 + row] = -Dot(axis[row], eye);
  }
  to_view[3] = to_view[7] = to_view[11] = 0;
  to_view[15] = 1;
  constexpr float kNear = 1.0f, kFar = 1e6f;
  std::memset(to_clip, 0, 16 * sizeof(float));
  to_clip[0] = deep / wide;
  to_clip[5] = deep / high;
  to_clip[8] = -Dot(c.ray_0, axis[0]) / wide;
  to_clip[9] = -Dot(c.ray_0, axis[1]) / high;
  to_clip[10] = kFar / (kFar - kNear);
  to_clip[14] = -kNear * kFar / (kFar - kNear);
  to_clip[11] = 1;
  return deep;
}

}  // namespace

struct Denoiser {
  nrd::Instance* instance = nullptr;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12DescriptorHeap> heap;
  ComPtr<ID3D12Resource> constants;
  uint8_t* mapped = nullptr;
  std::vector<ComPtr<ID3D12PipelineState>> pipelines;
  std::vector<ComPtr<ID3D12Resource>> kept, passing;
  std::vector<DXGI_FORMAT> kept_formats, passing_formats;
  uint32_t width = 0, height = 0, table = 0, textures = 0, step = 0, frame = 0;

  ~Denoiser() {
    if (instance) nrd::DestroyInstance(*instance);
  }
};

std::shared_ptr<Denoiser> MakeDenoiser(ID3D12Device* device, uint32_t width, uint32_t height, uint32_t slots) {
  auto d = std::make_shared<Denoiser>();
  d->device = device;
  d->width = width;
  d->height = height;
  const nrd::DenoiserDesc wanted = {kLight, nrd::Denoiser::RELAX_DIFFUSE_SH};
  nrd::InstanceCreationDesc create = {};
  create.denoisers = &wanted;
  create.denoisersNum = 1;
  const auto failed = [](const char* what) {
    REXGPU_WARN("GOWJ rays: the denoiser does not work ({})", what);
    return nullptr;
  };
  if (nrd::CreateInstance(create, d->instance) != nrd::Result::SUCCESS) return failed("instance");
  const nrd::InstanceDesc& desc = *nrd::GetInstanceDesc(*d->instance);
  if (desc.constantBufferMaxDataSize > kConstants) return failed("constants");

  d->textures = desc.descriptorPoolDesc.perSetTexturesMaxNum;
  d->table = d->textures + desc.descriptorPoolDesc.perSetStorageTexturesMaxNum;
  const D3D12_DESCRIPTOR_RANGE ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, d->textures, desc.resourcesBaseRegisterIndex, desc.resourcesSpaceIndex, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, d->table - d->textures, desc.resourcesBaseRegisterIndex, desc.resourcesSpaceIndex, d->textures}};
  D3D12_ROOT_PARAMETER p[2] = {};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  p[0].Descriptor = {desc.constantBufferRegisterIndex, desc.constantBufferAndSamplersSpaceIndex};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p[1].DescriptorTable = {2, ranges};
  std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(desc.samplersNum);
  for (uint32_t i = 0; i < desc.samplersNum; ++i) {
    D3D12_STATIC_SAMPLER_DESC& one = samplers[i];
    one = {};
    one.Filter = desc.samplers[i] == nrd::Sampler::NEAREST_CLAMP ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    one.AddressU = one.AddressV = one.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    one.MaxLOD = D3D12_FLOAT32_MAX;
    one.ShaderRegister = desc.samplersBaseRegisterIndex + i;
    one.RegisterSpace = desc.constantBufferAndSamplersSpaceIndex;
  }
  D3D12_ROOT_SIGNATURE_DESC rd = {2, p, desc.samplersNum, samplers.data(), D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob, error;
  if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
      FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&d->root))))
    return failed("root signature");

  for (uint32_t i = 0; i < desc.pipelinesNum; ++i) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC c = {};
    c.pRootSignature = d->root.Get();
    c.CS = {desc.pipelines[i].computeShaderDXIL.bytecode, SIZE_T(desc.pipelines[i].computeShaderDXIL.size)};
    if (FAILED(device->CreateComputePipelineState(&c, IID_PPV_ARGS(&d->pipelines.emplace_back())))) return failed(desc.pipelines[i].shaderIdentifier);
  }

  const auto picture = [&](const nrd::TextureDesc& t, std::vector<ComPtr<ID3D12Resource>>& pool, std::vector<DXGI_FORMAT>& formats) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC r = {};
    r.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    r.Width = (width + t.downsampleFactor - 1) / t.downsampleFactor;
    r.Height = (height + t.downsampleFactor - 1) / t.downsampleFactor;
    r.DepthOrArraySize = r.MipLevels = 1;
    r.Format = FormatOf(t.format);
    r.SampleDesc.Count = 1;
    r.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    formats.push_back(r.Format);
    return r.Format != DXGI_FORMAT_UNKNOWN &&
           SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &r, kReadable, nullptr, IID_PPV_ARGS(&pool.emplace_back())));
  };
  for (uint32_t i = 0; i < desc.permanentPoolSize; ++i)
    if (!picture(desc.permanentPool[i], d->kept, d->kept_formats)) return failed("pictures");
  for (uint32_t i = 0; i < desc.transientPoolSize; ++i)
    if (!picture(desc.transientPool[i], d->passing, d->passing_formats)) return failed("pictures");

  const D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * kDispatches * d->table, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  D3D12_HEAP_PROPERTIES up = {};
  up.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC b = {};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = uint64_t(slots) * kDispatches * kConstants;
  b.Height = b.DepthOrArraySize = b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&d->heap))) ||
      FAILED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&d->constants))) ||
      FAILED(d->constants->Map(0, nullptr, reinterpret_cast<void**>(&d->mapped))))
    return failed("memory");
  d->step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  REXGPU_WARN("GOWJ rays: NRD {}.{}, {} passes, {}x{}", NRD_VERSION_MAJOR, NRD_VERSION_MINOR, desc.pipelinesNum, width, height);
  return d;
}

void Denoise(ID3D12GraphicsCommandList* list, Denoiser& d, const DenoiseFrame& f) {
  nrd::CommonSettings c = {};
  const float still[3] = {};
  const float deep = Matrices(f.now, still, c.worldToViewMatrix, c.viewToClipMatrix);
  Matrices(f.before, f.travel, c.worldToViewMatrixPrev, c.viewToClipMatrixPrev);
  c.motionVectorScale[2] = deep;
  c.viewZScale = deep;
  c.resourceSize[0] = c.resourceSizePrev[0] = c.rectSize[0] = c.rectSizePrev[0] = uint16_t(d.width);
  c.resourceSize[1] = c.resourceSizePrev[1] = c.rectSize[1] = c.rectSizePrev[1] = uint16_t(d.height);
  c.frameIndex = d.frame++;
  c.accumulationMode = f.forget ? nrd::AccumulationMode::CLEAR_AND_RESTART : nrd::AccumulationMode::CONTINUE;
  nrd::RelaxSettings relax = {};
  relax.enableAntiFirefly = true;
  const nrd::DispatchDesc* dispatches = nullptr;
  uint32_t count = 0;
  if (nrd::SetCommonSettings(*d.instance, c) != nrd::Result::SUCCESS) return;
  nrd::SetDenoiserSettings(*d.instance, kLight, &relax);
  if (nrd::GetComputeDispatches(*d.instance, &kLight, 1, dispatches, count) != nrd::Result::SUCCESS || count > kDispatches) return;

  const nrd::InstanceDesc& desc = *nrd::GetInstanceDesc(*d.instance);
  std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> states;
  std::vector<D3D12_RESOURCE_BARRIER> barriers;
  const auto needs = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_STATES& now = states.try_emplace(r, kReadable).first->second;
    D3D12_RESOURCE_BARRIER b = {};
    if (now != state) {
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, now, state};
    } else if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      b.UAV.pResource = r;
    } else {
      return;
    }
    now = state;
    barriers.push_back(b);
  };

  ID3D12DescriptorHeap* heaps[] = {d.heap.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(d.root.Get());
  D3D12_GPU_VIRTUAL_ADDRESS constants = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const nrd::DispatchDesc& pass = dispatches[i];
    const uint32_t at = f.slot * kDispatches + i;
    if (pass.constantBufferDataSize && (!pass.constantBufferDataMatchesPreviousDispatch || !constants)) {
      std::memcpy(d.mapped + size_t(at) * kConstants, pass.constantBufferData, pass.constantBufferDataSize);
      constants = d.constants->GetGPUVirtualAddress() + uint64_t(at) * kConstants;
    }
    barriers.clear();
    uint32_t read = 0, written = d.textures;
    for (uint32_t k = 0; k < pass.resourcesNum; ++k) {
      const nrd::ResourceDesc& r = pass.resources[k];
      std::pair<ID3D12Resource*, DXGI_FORMAT> one = {nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT};
      switch (r.type) {
        case nrd::ResourceType::IN_MV: one.first = f.motion; break;
        case nrd::ResourceType::IN_NORMAL_ROUGHNESS: one = {f.normal, DXGI_FORMAT_R10G10B10A2_UNORM}; break;
        case nrd::ResourceType::IN_VIEWZ: one = {f.depth, DXGI_FORMAT_R32_FLOAT}; break;
        case nrd::ResourceType::IN_DIFF_SH0: one.first = f.light; break;
        case nrd::ResourceType::IN_DIFF_SH1: one.first = f.way; break;
        case nrd::ResourceType::OUT_DIFF_SH0: one.first = f.smooth_light; break;
        case nrd::ResourceType::OUT_DIFF_SH1: one.first = f.smooth_way; break;
        case nrd::ResourceType::PERMANENT_POOL: one = {d.kept[r.indexInPool].Get(), d.kept_formats[r.indexInPool]}; break;
        case nrd::ResourceType::TRANSIENT_POOL: one = {d.passing[r.indexInPool].Get(), d.passing_formats[r.indexInPool]}; break;
        default: break;
      }
      const bool writes = r.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE;
      D3D12_CPU_DESCRIPTOR_HANDLE handle = d.heap->GetCPUDescriptorHandleForHeapStart();
      handle.ptr += size_t(at * d.table + (writes ? written++ : read++)) * d.step;
      if (writes) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v = {};
        v.Format = one.second;
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        d.device->CreateUnorderedAccessView(one.first, nullptr, &v, handle);
      } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC v = {};
        v.Format = one.second;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        d.device->CreateShaderResourceView(one.first, &v, handle);
      }
      if (one.first) needs(one.first, writes ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : kReadable);
    }
    if (!barriers.empty()) list->ResourceBarrier(UINT(barriers.size()), barriers.data());
    D3D12_GPU_DESCRIPTOR_HANDLE table = d.heap->GetGPUDescriptorHandleForHeapStart();
    table.ptr += uint64_t(at) * d.table * d.step;
#ifdef GOWJ_DEV_TOOLS
    const std::wstring wide(pass.name, pass.name + std::strlen(pass.name));
    list->SetMarker(0, wide.c_str(), UINT((wide.size() + 1) * sizeof(wchar_t)));
#endif
    list->SetPipelineState(d.pipelines[pass.pipelineIndex].Get());
    if (desc.pipelines[pass.pipelineIndex].hasConstantData && constants) list->SetComputeRootConstantBufferView(0, constants);
    list->SetComputeRootDescriptorTable(1, table);
    list->Dispatch(pass.gridWidth, pass.gridHeight, 1);
  }
  barriers.clear();
  for (auto& [r, state] : states)
    if (state != kReadable) needs(r, kReadable);
  if (!barriers.empty()) list->ResourceBarrier(UINT(barriers.size()), barriers.data());
}

}  // namespace rex::graphics::d3d12::gowj
#endif
