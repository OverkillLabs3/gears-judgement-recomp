// Motion vectors of moving objects through stream output. See gowj_motion.h.
#include <rex/graphics/d3d12/gowj_motion.h>

#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/d3d12/command_processor.h>
#include <rex/graphics/d3d12/deferred_command_list.h>
#include <rex/graphics/d3d12/gowj_temporal.h>
#include <rex/graphics/register_file.h>
#include <rex/logging.h>

REXCVAR_DEFINE_BOOL(gowj_object_motion, true, "gfx",
                    "Give the upscaler the motion of characters and objects, not only the camera's");

namespace rex::graphics::d3d12::gowj {

struct Moving {
  uint32_t first_current, first_previous, count;
};

struct MotionPass {
  std::vector<Moving> draws;
  ID3D12Resource* mv = nullptr;
  uint32_t width = 0, height = 0;
  uint32_t viewport[4] = {};
  float jitter[2] = {};
  D3D12_GPU_DESCRIPTOR_HANDLE depth = {};
  uint64_t submission = 0;
};

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kMaxDraws = 512;                    // per frame
constexpr uint32_t kBufferBytes = 48u * 1024 * 1024;   // positions of one frame, both sets
constexpr uint32_t kStride = 16;

struct Known {
  uint64_t key;
  uint32_t offset, count;  // into the constants of that frame
};
struct Constants {
  std::vector<Known> draws;
  std::vector<float> data;
  float origin[3] = {};
};

struct Recording {
  ID3D12PipelineState* stream = nullptr;
  ID3D12PipelineState* restore = nullptr;
  uint32_t parameter = 0;
  D3D12_GPU_VIRTUAL_ADDRESS current = 0, previous = 0;
  D3D12_STREAM_OUTPUT_BUFFER_VIEW view_current = {}, view_previous = {};
  uint32_t count = 0;
  bool indexed = false;
};

struct {
  bool tried = false, ok = false;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12Resource> positions, counters, zeros;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> pipeline;
  ComPtr<ID3D12DescriptorHeap> rtv, srv;
  UINT srv_step = 0;
  uint32_t srv_slot = 0;
  std::unordered_map<const void*, ComPtr<ID3D12PipelineState>> streams;
  Constants last, now;
  std::vector<Moving> moving;
  std::vector<std::unique_ptr<Recording>> recordings[4];  // kept until the lists that use them were replayed
  uint32_t ring = 0;
  uint32_t used = 0;
  uint32_t viewport[4] = {};
  std::vector<std::unique_ptr<MotionPass>> passes;
} s;

const char kHlsl[] = R"(
cbuffer C : register(b0) { uint first_current, first_previous; float2 size; float2 jitter; };
ByteAddressBuffer positions : register(t0);
Texture2D<float> depth : register(t1);
struct V { float4 at : SV_Position; float4 current : A; float4 previous : B; };
V vs(uint id : SV_VertexID) {
  V o;
  o.current = asfloat(positions.Load4((first_current + id) * 16));
  o.previous = asfloat(positions.Load4((first_previous + id) * 16));
  o.at = o.current;
  return o;
}
float2 ps(V i) : SV_Target {
  float seen = depth[uint2(i.at.xy)];
  if (abs(i.at.z - seen) > 0.004 * seen + 1e-6 || i.previous.w < 1e-4) discard;
  float2 now = i.current.xy / i.current.w - jitter;
  float2 was = i.previous.xy / i.previous.w;
  return (was - now) * float2(0.5, -0.5) * size;
}
)";

typedef HRESULT(WINAPI* PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                     LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

bool Init(D3D12CommandProcessor& cp) {
  if (s.tried) return s.ok;
  s.tried = true;
  s.device = cp.GetD3D12Provider().GetDevice();
  ID3D12Device* dev = s.device.Get();
  auto buffer = [&](uint64_t bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = heap;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&out)));
  };
  if (!buffer(kBufferBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, s.positions) ||
      !buffer(kMaxDraws * 16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, s.counters) ||
      !buffer(kMaxDraws * 16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, s.zeros))
    return false;
  void* mapped = nullptr;
  if (FAILED(s.zeros->Map(0, nullptr, &mapped))) return false;
  s.positions->SetName(L"motion positions");
  s.counters->SetName(L"motion counters");
  std::memset(mapped, 0, kMaxDraws * 16);
  s.zeros->Unmap(0, nullptr);

  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
  D3D12_ROOT_PARAMETER p[3] = {};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  p[0].Constants = {0, 0, 6};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  p[1].Descriptor = {0, 0};
  p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p[2].DescriptorTable = {1, &range};
  D3D12_ROOT_SIGNATURE_DESC rd = {};
  rd.NumParameters = 3;
  rd.pParameters = p;
  ComPtr<ID3DBlob> blob, error, vs, ps;
  if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
      FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&s.root))))
    return false;
  HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
  const auto compile = m ? reinterpret_cast<PFN_Compile>(GetProcAddress(m, "D3DCompile")) : nullptr;
  if (!compile ||
      FAILED(compile(kHlsl, sizeof kHlsl - 1, "gowj_object_motion", nullptr, nullptr, "vs", "vs_5_0", 1 << 15, 0, &vs, &error)) ||
      FAILED(compile(kHlsl, sizeof kHlsl - 1, "gowj_object_motion", nullptr, nullptr, "ps", "ps_5_0", 1 << 15, 0, &ps, &error))) {
    REXGPU_WARN("GOWJ motion: shader failed: {}", error ? static_cast<const char*>(error->GetBufferPointer()) : "no compiler");
    return false;
  }
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
  d.pRootSignature = s.root.Get();
  d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
  d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
  d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  d.SampleMask = UINT_MAX;
  d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  d.RasterizerState.DepthClipEnable = TRUE;
  d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  d.NumRenderTargets = 1;
  d.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
  d.SampleDesc.Count = 1;
  if (FAILED(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&s.pipeline)))) return false;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.rtv)))) return false;
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.srv)))) return false;
  s.srv_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  s.ok = true;
  return true;
}

ID3D12PipelineState* StreamPipeline(const MotionDraw& draw) {
  auto [it, added] = s.streams.try_emplace(draw.vs_binary);
  if (added) {
    const D3D12_SO_DECLARATION_ENTRY entry = {0, "SV_Position", 0, 0, 4, 0};
    const UINT stride = kStride;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = draw.root_signature;
    d.VS = {draw.vs_binary, draw.vs_binary_size};
    d.StreamOutput = {&entry, 1, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.SampleDesc.Count = 1;
    const HRESULT hr = s.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&it->second));
    if (FAILED(hr)) {
      static int logged = 0;
      if (logged++ < 5) REXGPU_WARN("GOWJ motion: no stream output for shader {:016X} (0x{:08X})", draw.vs_hash, uint32_t(hr));
    }
  }
  return it->second.Get();
}

void Record(ID3D12GraphicsCommandList* list, void* user) {
  const Recording& r = *static_cast<const Recording*>(user);
  list->SetPipelineState(r.stream);
  auto run = [&](const D3D12_STREAM_OUTPUT_BUFFER_VIEW& view) {
    list->SOSetTargets(0, 1, &view);
    if (r.indexed)
      list->DrawIndexedInstanced(r.count, 1, 0, 0, 0);
    else
      list->DrawInstanced(r.count, 1, 0, 0);
  };
  run(r.view_current);
  list->SetGraphicsRootConstantBufferView(r.parameter, r.previous);
  run(r.view_previous);
  list->SetGraphicsRootConstantBufferView(r.parameter, r.current);
  const D3D12_STREAM_OUTPUT_BUFFER_VIEW none = {};
  list->SOSetTargets(0, 1, &none);
  list->SetPipelineState(r.restore);
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER t = {};
  t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  t.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  list->ResourceBarrier(1, &t);
}

void BeginStream(ID3D12GraphicsCommandList* list, void*) {
  Transition(list, s.counters.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  list->CopyBufferRegion(s.counters.Get(), 0, s.zeros.Get(), 0, kMaxDraws * 16);
  Transition(list, s.counters.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT);
  Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_STREAM_OUT);
}

}  // namespace

bool MotionNoteDraw(D3D12CommandProcessor& cp, const RegisterFile& regs, const MotionDraw& draw) {
  if (!REXCVAR_GET(gowj_object_motion) || !Init(cp)) return false;
  Constants& now = s.now;
  Known k;
  k.key = draw.vs_hash ^ (draw.geometry * 0x9E3779B97F4A7C15ull) ^ (uint64_t(draw.vertex_count) << 40);
  k.offset = uint32_t(now.data.size());
  const float* c = reinterpret_cast<const float*>(&regs.values[XE_GPU_REG_SHADER_CONSTANT_000_X]);
  if (now.draws.empty()) {
    std::memcpy(now.origin, c + 5 * 4, sizeof now.origin);
    std::memcpy(s.viewport, draw.viewport, sizeof s.viewport);
  }
  for (uint32_t w = 0; w < 4; ++w)
    for (uint64_t bits = draw.float_bitmap[w]; bits; bits &= bits - 1) {
      const float* row = c + (w * 64 + _tzcnt_u64(bits)) * 4;
      now.data.insert(now.data.end(), row, row + 4);
    }
  k.count = uint32_t(now.data.size()) - k.offset;
  now.draws.push_back(k);
  if (!k.count || std::memcmp(s.viewport, draw.viewport, sizeof s.viewport) != 0) return false;

  // The same draw of the last frame. Meshes that are placed several times (every soldier has the same rifle) share a
  // key: the one that stands nearest is taken, and one that only moved with the camera stands still. c7..c13 place the
  // mesh. What follows is only to be trusted for shaders that name each constant: a skinned one counts all 256 as its
  // own, but a rifle fills a few of them and the rest is left over from other draws.
  const auto range = std::equal_range(s.last.draws.begin(), s.last.draws.end(), k,
                                      [](const Known& a, const Known& b) { return a.key < b.key; });
  const float* mine = now.data.data() + k.offset;
  const float* best = nullptr;
  double nearest = 1e30;
  const float shift[3] = {now.origin[0] - s.last.origin[0], now.origin[1] - s.last.origin[1], now.origin[2] - s.last.origin[2]};
  for (auto it = range.first; it != range.second; ++it) {
    if (it->count != k.count) continue;
    const float* theirs = s.last.data.data() + it->offset;
    double distance = 0, placed = 0;
    uint32_t at = 0;
    bool still = true;
    for (uint32_t w = 0; w < 4; ++w)
      for (uint64_t bits = draw.float_bitmap[w]; bits; bits &= bits - 1, at += 4) {
        const uint32_t row = w * 64 + uint32_t(_tzcnt_u64(bits));
        if (row <= 6 || std::memcmp(mine + at, theirs + at, 16) == 0) continue;  // c0..c6 belong to the view
        double same = 0, moved = 0;
        for (int i = 0; i < 4; ++i) {
          const double d = std::fabs(double(mine[at + i]) - theirs[at + i]);
          same += d;
          moved += i < 3 ? std::fabs(double(mine[at + i]) - theirs[at + i] - shift[i]) : d;
        }
        // A position relative to the camera, not a row of a rotation.
        const float size = std::max({std::fabs(mine[at]), std::fabs(mine[at + 1]), std::fabs(mine[at + 2])});
        if (moved < 0.02 && size > 20.0f) continue;
        still = false;
        if (row <= 13) placed += std::min(same, moved);
        distance += std::min(same, moved) * (row > 13 && k.count == 256 * 4 ? 1e-6 : 1.0);
      }
    if (still) return false;
    // Further than anything moves in one frame: it is another one, and this one has just come into view.
    if (placed > 60.0) continue;
    if (distance < nearest) {
      nearest = distance;
      best = theirs;
    }
  }
  if (!best || s.moving.size() >= kMaxDraws) return false;
  const uint32_t bytes = draw.vertex_count * kStride;
  if (s.used + bytes * 2 > kBufferBytes) return false;
  ID3D12PipelineState* stream = StreamPipeline(draw);
  if (!stream) return false;

  auto r = std::make_unique<Recording>();
  uint8_t* upload = cp.GetConstantBufferPool().Request(cp.GetCurrentFrame(), k.count * 4,
                                                       D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
                                                       &r->previous);
  if (!upload) return false;
  std::memcpy(upload, best, k.count * 4);
  r->stream = stream;
  r->restore = draw.pipeline;
  r->parameter = draw.constants_parameter;
  r->current = draw.constants;
  r->count = draw.vertex_count;
  r->indexed = draw.indexed;
  const D3D12_GPU_VIRTUAL_ADDRESS base = s.positions->GetGPUVirtualAddress();
  const D3D12_GPU_VIRTUAL_ADDRESS counter = s.counters->GetGPUVirtualAddress() + s.moving.size() * 16;
  r->view_current = {base + s.used, bytes, counter};
  r->view_previous = {base + s.used + bytes, bytes, counter + 8};
  DeferredCommandList& list = cp.GetDeferredCommandList();
  if (s.moving.empty()) list.Callback(&BeginStream, nullptr);
  list.Callback(&Record, r.get());
  s.moving.push_back({s.used / kStride, (s.used + bytes) / kStride, draw.vertex_count});
  s.used += bytes * 2;
  s.recordings[s.ring].push_back(std::move(r));
  return true;
}

void MotionBeginFrame() {
  s.last.draws.swap(s.now.draws);
  s.last.data.swap(s.now.data);
  std::memcpy(s.last.origin, s.now.origin, sizeof s.last.origin);
  std::stable_sort(s.last.draws.begin(), s.last.draws.end(), [](const Known& a, const Known& b) { return a.key < b.key; });
  s.now.draws.clear();
  s.now.data.clear();
}

void EndStream(ID3D12GraphicsCommandList* list, void*) {
  Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COMMON);
  Transition(list, s.counters.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COMMON);
}

namespace {
MotionPass* MakePass(D3D12CommandProcessor& cp, ID3D12Resource* mv, ID3D12Resource* depth, uint32_t width, uint32_t height, float jitter_x,
                     float jitter_y) {
  auto pass = std::make_unique<MotionPass>();
  pass->mv = mv;
  pass->width = width;
  pass->height = height;
  std::memcpy(pass->viewport, s.viewport, sizeof pass->viewport);
  pass->jitter[0] = 2.0f * jitter_x / float(width);
  pass->jitter[1] = -2.0f * jitter_y / float(height);
  pass->submission = cp.GetCurrentSubmission();
  const uint32_t slot = s.srv_slot++ % 16;
  D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
  d.Format = DXGI_FORMAT_R32_FLOAT;
  d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  d.Texture2D.MipLevels = 1;
  D3D12_CPU_DESCRIPTOR_HANDLE at = s.srv->GetCPUDescriptorHandleForHeapStart();
  at.ptr += size_t(slot) * s.srv_step;
  s.device->CreateShaderResourceView(depth, &d, at);
  pass->depth = s.srv->GetGPUDescriptorHandleForHeapStart();
  pass->depth.ptr += uint64_t(slot) * s.srv_step;
  s.passes.push_back(std::move(pass));
  return s.passes.back().get();
}

void DrawMoving(ID3D12GraphicsCommandList* list, const MotionPass* p, D3D12_CPU_DESCRIPTOR_HANDLE rtv) {
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  const D3D12_VIEWPORT vp = {float(p->viewport[0]), float(p->viewport[1]), float(p->viewport[2]), float(p->viewport[3]), 0.0f, 1.0f};
  const D3D12_RECT rect = {0, 0, LONG(p->width), LONG(p->height)};
  list->RSSetViewports(1, &vp);
  list->RSSetScissorRects(1, &rect);
  ID3D12DescriptorHeap* heaps[] = {s.srv.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetGraphicsRootSignature(s.root.Get());
  list->SetPipelineState(s.pipeline.Get());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->SetGraphicsRootShaderResourceView(1, s.positions->GetGPUVirtualAddress());
  list->SetGraphicsRootDescriptorTable(2, p->depth);
  for (const Moving& m : p->draws) {
    struct { uint32_t a, b; float w, h, jx, jy; } c = {m.first_current, m.first_previous, float(p->viewport[2]), float(p->viewport[3]), p->jitter[0], p->jitter[1]};
    list->SetGraphicsRoot32BitConstants(0, 6, &c, 0);
    list->DrawInstanced(m.count, 1, 0, 0);
  }
}
}  // namespace

MotionPass* MotionPrepare(D3D12CommandProcessor& cp, ID3D12Resource* mv, ID3D12Resource* depth, uint32_t width,
                          uint32_t height, float jitter_x, float jitter_y) {
  std::erase_if(s.passes, [&](const auto& p) { return cp.GetCompletedSubmission() >= p->submission; });
  if (s.moving.empty()) return nullptr;
#ifdef GOWJ_DEV_TOOLS
  static uint32_t frames = 0;
  if (frames++ % 600 == 0)
    REXGPU_WARN("GOWJ motion: {} of {} draws moved, {} vertices", s.moving.size(), s.last.draws.size(), s.used / kStride / 2);
#endif
  MotionPass* pass = MakePass(cp, mv, depth, width, height, jitter_x, jitter_y);
  pass->draws.swap(s.moving);
  s.used = 0;
  // The recordings of a list are read when it is replayed, at the latest at the end of the submission.
  s.ring = (s.ring + 1) % 4;
  s.recordings[s.ring].clear();
  return pass;
}

MotionPass* MotionPrepareEarly(D3D12CommandProcessor& cp, ID3D12Resource* mv, ID3D12Resource* depth, uint32_t width, uint32_t height, float jitter_x,
                               float jitter_y) {
  if (!s.ok) return nullptr;
  MotionPass* pass = MakePass(cp, mv, depth, width, height, jitter_x, jitter_y);
  pass->draws = s.moving;
  return pass;
}

void MotionRecord(ID3D12GraphicsCommandList* list, MotionPass* p) {
  Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  const D3D12_CPU_DESCRIPTOR_HANDLE rtv = s.rtv->GetCPUDescriptorHandleForHeapStart();
  s.device->CreateRenderTargetView(p->mv, nullptr, rtv);
  DrawMoving(list, p, rtv);
  Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
  Transition(list, s.counters.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COMMON);
}

void MotionRecordEarly(ID3D12GraphicsCommandList* list, MotionPass* p) {
  constexpr D3D12_RESOURCE_STATES kReadable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  Transition(list, p->mv, kReadable, D3D12_RESOURCE_STATE_RENDER_TARGET);
  const D3D12_CPU_DESCRIPTOR_HANDLE rtv = s.rtv->GetCPUDescriptorHandleForHeapStart();
  s.device->CreateRenderTargetView(p->mv, nullptr, rtv);
  const float none[4] = {kMotionNone, kMotionNone, 0, 0};
  list->ClearRenderTargetView(rtv, none, 0, nullptr);
  if (!p->draws.empty()) {
    Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    DrawMoving(list, p, rtv);
    Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_STREAM_OUT);
  }
  Transition(list, p->mv, D3D12_RESOURCE_STATE_RENDER_TARGET, kReadable);
}

// A frame that ended without an upscale leaves nothing behind.
void MotionDiscard(D3D12CommandProcessor& cp) {
  if (s.moving.empty()) return;
  cp.GetDeferredCommandList().Callback(&EndStream, nullptr);
  s.moving.clear();
  s.used = 0;
  s.ring = (s.ring + 1) % 4;
  s.recordings[s.ring].clear();
}

}  // namespace rex::graphics::d3d12::gowj
