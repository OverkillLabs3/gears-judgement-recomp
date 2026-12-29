// gowj - ReXGlue Recompiled Project
//
// Final-image pipeline: SMAA 1x -> AMD FSR 1.0 EASU -> FSR RCAS.
//
// The runtime's presenter carries FSR/CAS paths behind REX_HAS_FIDELITYFX_SDK, but
// the prebuilt rexruntime.dll was compiled without them (its present_effect help
// text offers only "bilinear"), so the guest output (2560x1440 at the shipped
// draw_resolution_scale=2) was stretched to the 3840x2160 panel bilinearly, with
// no anti-aliasing beyond whatever the game drew.
//
// This redraws the final image ourselves, without touching runtime internals:
//  * Input: HookRefresh (gowj_perf_watch.cpp) wraps the presenter's refresher and
//    hands the guest output texture - D3D12GuestOutputRefreshContext::
//    resource_uav_capable, R10G10B10A2, left in PIXEL_SHADER_RESOURCE - to
//    GowjFsrNoteGuestOutput.
//  * Output: the runtime's REAL swap chain is patched at creation (factory import +
//    vtable hooks; a probe swap chain's vtable measured NOT to be the runtime's).
//    Right before each Present, on the runtime's own direct queue - captured from
//    the CreateSwapChain* call, because a D3D12 swap chain's GetDevice returns the
//    device, never the queue (that is why the first build never ran):
//       SMAA edges -> weights -> neighborhood blend   (guest size)
//       EASU (or bilinear) -> intermediate            (back-buffer size)
//       RCAS -> back buffer
//  * Skipped while the runtime's ImGui (F4 settings / ` console) is open, so those
//    windows, which are painted into the back buffer, stay visible.
// Shaders: gowj/src/fsr/*.hlsl, precompiled to fsr/g_*.h by fxc.

#include "gowj_fsr.h"

#include "gowj_latency.h"
#ifdef GOWJ_DEV_TOOLS
struct ID3D12CommandQueue;
extern "C" void GowjLatencyShown(ID3D12CommandQueue* queue);
#endif
#include "gowj_overlay.h"

#include <windows.h>
#include <d3d12.h>
#include <mmsystem.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

#define A_CPU 1
#include "../third_party/fsr1/ffx_a.h"
#include "../third_party/fsr1/ffx_fsr1.h"
#include "../third_party/smaa/AreaTex.h"
#include "../third_party/smaa/SearchTex.h"

#include "fsr/g_fsr_easu_ps.h"
#include "fsr/g_fsr_rcas_ps.h"
#include "fsr/g_hdr_ps.h"
#include "fsr/g_fsr_vs.h"
#include "fsr/g_smaa_BilinearPS.h"
#include "fsr/g_smaa_BlendPS.h"
#include "fsr/g_smaa_BlendVS.h"
#include "fsr/g_smaa_EdgePS.h"
#include "fsr/g_smaa_EdgeVS.h"
#include "fsr/g_smaa_PlainVS.h"
#include "fsr/g_smaa_WeightPS.h"
#include "fsr/g_smaa_WeightVS.h"

extern "C" void GowjTestInput(char kind, int a, int b);
extern "C" bool GowjOverlayOpen();

REXCVAR_DEFINE_BOOL(gowj_hdr, false, "gfx", "HDR output when Windows has HDR switched on for the screen");
REXCVAR_DEFINE_DOUBLE(gowj_hdr_paper_white, 200.0, "gfx", "HDR: brightness of ordinary white and the HUD in nits (80 to 500)");
REXCVAR_DEFINE_DOUBLE(gowj_hdr_peak, 0.0, "gfx", "HDR: brightest highlights in nits, 0 = what the screen reports");
REXCVAR_DEFINE_BOOL(gowj_fsr, true, "gfx",
                    "Final-image pipeline (SMAA + FSR 1.0). False = the runtime's own "
                    "bilinear stretch, untouched.");
REXCVAR_DEFINE_BOOL(gowj_smaa, true, "gfx",
                    "SMAA 1x anti-aliasing on the guest output before upscaling.");
REXCVAR_DEFINE_BOOL(gowj_fsr_easu, true, "gfx",
                    "FSR EASU edge-adaptive upscaling to the panel. False = bilinear.");
REXCVAR_DEFINE_DOUBLE(gowj_fsr_sharpness, 0.5, "gfx",
                      "FSR RCAS sharpness reduction in stops: 0 = sharpest, 2 = softest.");

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kFrames = 6;  // two a picture with HDR
constexpr UINT kSrvPerFrame = 32;
constexpr UINT kRtvPerFrame = 16;
constexpr DXGI_FORMAT kColor = DXGI_FORMAT_R10G10B10A2_UNORM;

std::mutex g_guest_mu;
ComPtr<ID3D12Resource> g_guest;  // latest refreshed guest output
uint32_t g_guest_w = 0, g_guest_h = 0;

std::mutex g_queue_mu;
std::atomic<bool> g_probing{false};  // our own throwaway swap chain is being created
ComPtr<ID3D12CommandQueue> g_chain_queue;  // queue the runtime created its swap chain on

struct Tex {
  ComPtr<ID3D12Resource> res;
  UINT w = 0, h = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
};

struct State {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> easu, bilinear, rcas, edge, weight, blend, hdr;
  DXGI_FORMAT back_format = DXGI_FORMAT_UNKNOWN;
  ComPtr<ID3D12DescriptorHeap> srv_heap, rtv_heap;
  UINT srv_inc = 0, rtv_inc = 0;
  ComPtr<ID3D12CommandAllocator> alloc[kFrames];
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  HANDLE fence_event = nullptr;
  UINT64 fence_value = 0;
  UINT64 frame_fence[kFrames] = {};
  UINT frame = 0;
  Tex inter, edges, weights, smaa_out, area, search, plain, before_hdr;
  bool failed = false;
};
State g;
std::mutex g_state_mu;

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT,
                                               const DXGI_PRESENT_PARAMETERS*);
PresentFn g_present = nullptr;
Present1Fn g_present1 = nullptr;

bool Fail(const char* what, HRESULT hr) {
  REXLOG_WARN("FSR {} failed hr={:08x} - final-image pipeline disabled for this session", what,
              static_cast<uint32_t>(hr));
  g.failed = true;
  return false;
}

// One log line per distinct reason the pipeline did not run, so a silent no-op
// (the first build's failure mode) cannot happen again.
void Skip(int reason, const char* why) {
  static std::atomic<uint32_t> seen{0};
  if (!(seen.fetch_or(1u << reason) & (1u << reason))) {
    REXLOG_WARN("FSR pipeline skipped: {}", why);
  }
}

void WaitAll() {
  for (UINT64 v : g.frame_fence) {
    if (v && g.fence->GetCompletedValue() < v) {
      g.fence->SetEventOnCompletion(v, g.fence_event);
      WaitForSingleObject(g.fence_event, 2000);
    }
  }
}

ComPtr<ID3D12PipelineState> Pso(const void* vs, size_t vs_size, const void* ps, size_t ps_size,
                                DXGI_FORMAT fmt) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
  pd.pRootSignature = g.root.Get();
  pd.VS = {vs, vs_size};
  pd.PS = {ps, ps_size};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = fmt;
  pd.SampleDesc.Count = 1;
  ComPtr<ID3D12PipelineState> pso;
  const HRESULT hr = g.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
  if (FAILED(hr)) Fail("pipeline", hr);
  return pso;
}

bool BuildRoot() {
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
  D3D12_ROOT_PARAMETER params[2]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable = {1, &range};
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants = {0, 0, 16};
  params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;  // SMAA VS reads metrics
  D3D12_STATIC_SAMPLER_DESC samp{};
  samp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  samp.MaxLOD = D3D12_FLOAT32_MAX;
  samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_SIGNATURE_DESC rs{2, params, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*,
                                       D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
  auto serialize = reinterpret_cast<SerializeFn>(
      GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12SerializeRootSignature"));
  ComPtr<ID3DBlob> blob, err;
  HRESULT hr = serialize ? serialize(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err) : E_FAIL;
  if (FAILED(hr)) return Fail("root signature serialize", hr);
  hr = g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&g.root));
  if (FAILED(hr)) return Fail("CreateRootSignature", hr);
  g.easu = Pso(g_fsr_vs, sizeof(g_fsr_vs), g_fsr_easu_ps, sizeof(g_fsr_easu_ps), kColor);
  g.bilinear = Pso(g_smaa_PlainVS, sizeof(g_smaa_PlainVS), g_smaa_BilinearPS,
                   sizeof(g_smaa_BilinearPS), kColor);
  g.edge = Pso(g_smaa_EdgeVS, sizeof(g_smaa_EdgeVS), g_smaa_EdgePS, sizeof(g_smaa_EdgePS),
               DXGI_FORMAT_R8G8_UNORM);
  g.weight = Pso(g_smaa_WeightVS, sizeof(g_smaa_WeightVS), g_smaa_WeightPS,
                 sizeof(g_smaa_WeightPS), DXGI_FORMAT_R8G8B8A8_UNORM);
  g.blend = Pso(g_smaa_BlendVS, sizeof(g_smaa_BlendVS), g_smaa_BlendPS, sizeof(g_smaa_BlendPS),
                kColor);
  return !g.failed;
}

bool MakeTex(Tex& t, UINT w, UINT h, DXGI_FORMAT fmt, bool rt) {
  if (t.res && t.w == w && t.h == h && t.fmt == fmt) return true;
  WaitAll();  // earlier frames may still read the old texture
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rd{};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd.Width = w;
  rd.Height = h;
  rd.DepthOrArraySize = 1;
  rd.MipLevels = 1;
  rd.Format = fmt;
  rd.SampleDesc.Count = 1;
  rd.Flags = rt ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
  t.res.Reset();
  const HRESULT hr = g.device->CreateCommittedResource(
      &hp, D3D12_HEAP_FLAG_NONE, &rd,
      rt ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
      IID_PPV_ARGS(&t.res));
  if (FAILED(hr)) return Fail("texture", hr);
  t.w = w;
  t.h = h;
  t.fmt = fmt;
  return true;
}

// SMAA's precomputed area/search lookup textures, uploaded once.
bool UploadLookups() {
  if (!MakeTex(g.area, AREATEX_WIDTH, AREATEX_HEIGHT, DXGI_FORMAT_R8G8_UNORM, false) ||
      !MakeTex(g.search, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, DXGI_FORMAT_R8_UNORM, false)) {
    return false;
  }
  struct Src {
    Tex* t;
    const unsigned char* bytes;
    UINT pitch;
  } srcs[2] = {{&g.area, areaTexBytes, AREATEX_PITCH}, {&g.search, searchTexBytes, SEARCHTEX_PITCH}};
  ComPtr<ID3D12Resource> upload[2];
  g.alloc[0]->Reset();
  g.list->Reset(g.alloc[0].Get(), nullptr);
  for (int i = 0; i < 2; ++i) {
    D3D12_RESOURCE_DESC td = srcs[i].t->res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    g.device->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT hr = g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&upload[i]));
    if (FAILED(hr)) return Fail("upload buffer", hr);
    uint8_t* p = nullptr;
    upload[i]->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < srcs[i].t->h; ++y) {
      std::memcpy(p + fp.Offset + y * fp.Footprint.RowPitch, srcs[i].bytes + y * srcs[i].pitch,
                  srcs[i].pitch);
    }
    upload[i]->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{srcs[i].t->res.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src{upload[i].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = fp;
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = srcs[i].t->res.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->ResourceBarrier(1, &b);
  }
  g.list->Close();
  ID3D12CommandList* lists[] = {g.list.Get()};
  g.queue->ExecuteCommandLists(1, lists);
  g.queue->Signal(g.fence.Get(), ++g.fence_value);
  g.fence->SetEventOnCompletion(g.fence_value, g.fence_event);
  WaitForSingleObject(g.fence_event, 5000);  // upload buffers die at scope end
  return true;
}

bool EnsureDevice() {
  ComPtr<ID3D12CommandQueue> queue;
  {
    std::lock_guard lock(g_queue_mu);
    queue = g_chain_queue;
  }
  if (!queue) {
    Skip(0, "no command queue captured from the runtime's swap-chain creation");
    return false;
  }
  if (g.queue.Get() == queue.Get() && g.device) return true;
  g = State{};
  g.queue = queue;
  HRESULT hr = queue->GetDevice(IID_PPV_ARGS(&g.device));
  if (FAILED(hr)) return Fail("queue GetDevice", hr);
  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kFrames * kSrvPerFrame,
                                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(hr = g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.srv_heap))))
    return Fail("SRV heap", hr);
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kFrames * kRtvPerFrame, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  if (FAILED(hr = g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtv_heap))))
    return Fail("RTV heap", hr);
  g.srv_inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  g.rtv_inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  for (auto& a : g.alloc) {
    if (FAILED(hr = g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     IID_PPV_ARGS(&a))))
      return Fail("allocator", hr);
  }
  if (FAILED(hr = g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc[0].Get(),
                                              nullptr, IID_PPV_ARGS(&g.list))))
    return Fail("command list", hr);
  g.list->Close();
  if (FAILED(hr = g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence))))
    return Fail("fence", hr);
  g.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!BuildRoot() || !UploadLookups()) return false;
  REXLOG_INFO("FSR initialized on the runtime's queue (SMAA lookups uploaded)");
  return true;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                                  D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = r;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = from;
  b.Transition.StateAfter = to;
  return b;
}

struct Frame {
  UINT f;
  UINT next_srv = 0, next_rtv = 0;
  D3D12_CPU_DESCRIPTOR_HANDLE Srv(UINT i) const {
    auto h = g.srv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(f * kSrvPerFrame + i) * g.srv_inc;
    return h;
  }
  D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT i) const {
    auto h = g.srv_heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += UINT64(f * kSrvPerFrame + i) * g.srv_inc;
    return h;
  }
  // A 3-SRV table; unused slots get a null descriptor.
  D3D12_GPU_DESCRIPTOR_HANDLE Table(ID3D12Resource* a, ID3D12Resource* b = nullptr,
                                    ID3D12Resource* c = nullptr) {
    const UINT base = next_srv;
    next_srv += 3;
    ID3D12Resource* rs[3] = {a, b, c};
    for (UINT i = 0; i < 3; ++i) {
      D3D12_SHADER_RESOURCE_VIEW_DESC null_desc{};
      null_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      null_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      null_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      null_desc.Texture2D.MipLevels = 1;
      g.device->CreateShaderResourceView(rs[i], rs[i] ? nullptr : &null_desc, Srv(base + i));
    }
    return SrvGpu(base);
  }
  D3D12_CPU_DESCRIPTOR_HANDLE Rtv(ID3D12Resource* r) {
    auto h = g.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(f * kRtvPerFrame + next_rtv++) * g.rtv_inc;
    g.device->CreateRenderTargetView(r, nullptr, h);
    return h;
  }
};

// Draws a full-screen triangle into `target` (which the caller has made a
// render target). `clear` zeroes it first (SMAA discards where it has nothing).
void Pass(Frame& fr, ID3D12PipelineState* pso, ID3D12Resource* target, UINT w, UINT h,
          D3D12_GPU_DESCRIPTOR_HANDLE table, const uint32_t* k, bool clear) {
  auto* l = g.list.Get();
  const auto rtv = fr.Rtv(target);
  if (clear) {
    const float zero[4] = {0, 0, 0, 0};
    l->ClearRenderTargetView(rtv, zero, 0, nullptr);
  }
  l->SetPipelineState(pso);
  l->SetGraphicsRootSignature(g.root.Get());
  ID3D12DescriptorHeap* heaps[] = {g.srv_heap.Get()};
  l->SetDescriptorHeaps(1, heaps);
  l->SetGraphicsRootDescriptorTable(0, table);
  l->SetGraphicsRoot32BitConstants(1, 16, k, 0);
  D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
  D3D12_RECT sr{0, 0, LONG(w), LONG(h)};
  l->RSSetViewports(1, &vp);
  l->RSSetScissorRects(1, &sr);
  l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  l->DrawInstanced(3, 1, 0, 0);
}

// Render-target pass on one of our own textures (kept in PIXEL_SHADER_RESOURCE).
void OwnPass(Frame& fr, ID3D12PipelineState* pso, Tex& t, D3D12_GPU_DESCRIPTOR_HANDLE table,
             const uint32_t* k, bool clear) {
  auto b = Transition(t.res.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                      D3D12_RESOURCE_STATE_RENDER_TARGET);
  g.list->ResourceBarrier(1, &b);
  Pass(fr, pso, t.res.Get(), t.w, t.h, table, k, clear);
  b = Transition(t.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  g.list->ResourceBarrier(1, &b);
}

Frame BeginFrame() {
  Frame fr{g.frame};
  g.frame = (g.frame + 1) % kFrames;
  if (g.frame_fence[fr.f] && g.fence->GetCompletedValue() < g.frame_fence[fr.f]) {
    g.fence->SetEventOnCompletion(g.frame_fence[fr.f], g.fence_event);
    WaitForSingleObject(g.fence_event, 1000);
  }
  g.alloc[fr.f]->Reset();
  g.list->Reset(g.alloc[fr.f].Get(), nullptr);
  return fr;
}

bool EndFrame(const Frame& fr) {
  if (FAILED(g.list->Close())) {
    Fail("command list Close", E_FAIL);
    return false;
  }
  ID3D12CommandList* lists[] = {g.list.Get()};
  g.queue->ExecuteCommandLists(1, lists);
  g.queue->Signal(g.fence.Get(), ++g.fence_value);
  g.frame_fence[fr.f] = g.fence_value;
  return true;
}

std::atomic<bool> g_made_up{false};  // the game presents to AMD's frame generation swap chain
bool g_plain_ready = false;          // g.plain goes with the picture about to be presented

template <typename T>
T PluginFunction(const char* name) {
  HMODULE m = GetModuleHandleA("rexgpu-xenos.dll");
  return m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
}

void Apply(IDXGISwapChain* sc) {
  g_plain_ready = false;
  if (!REXCVAR_GET(gowj_fsr)) return;
  if (GowjOverlayOpen()) return;  // leave the runtime's ImGui visible
  std::lock_guard lock(g_state_mu);
  if (g.failed || !EnsureDevice() || g.failed) return;
  ComPtr<IDXGISwapChain3> sc3;
  if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) return Skip(1, "no IDXGISwapChain3");
  DXGI_SWAP_CHAIN_DESC1 desc{};
  sc3->GetDesc1(&desc);
  if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
      desc.Format != DXGI_FORMAT_R10G10B10A2_UNORM) {
    return Skip(2, "unsupported back-buffer format");
  }
  ComPtr<ID3D12Resource> back;
  if (FAILED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back))))
    return Skip(3, "GetBuffer failed");
  const UINT ow = desc.Width, oh = desc.Height;
  ComPtr<ID3D12Resource> guest;
  uint32_t gw = 0, gh = 0;
  {
    std::lock_guard glock(g_guest_mu);
    guest = g_guest;
    gw = g_guest_w;
    gh = g_guest_h;
  }
  if (!guest || !gw || !gh) return Skip(4, "no guest output captured yet");
  if (g.back_format != desc.Format) {
    g.rcas = Pso(g_fsr_vs, sizeof(g_fsr_vs), g_fsr_rcas_ps, sizeof(g_fsr_rcas_ps), desc.Format);
    if (g.failed) return;
    g.back_format = desc.Format;
  }
  // A temporal upscaler already resolves edges; SMAA on top would only soften the picture. The plugin
  // reports a running upscaler as "<name> <mode>: render WxH, output WxH"; a failure has no "render".
  const std::string up_status = rex::cvar::GetFlagByName("gowj_upscale_status");
  const bool rebuilt = up_status.find(": render ") != std::string::npos;
  const bool smaa = REXCVAR_GET(gowj_smaa) && !rebuilt;
  const bool easu = REXCVAR_GET(gowj_fsr_easu) && gw < ow;
  if (!MakeTex(g.inter, ow, oh, kColor, true)) return;
  if (smaa && (!MakeTex(g.edges, gw, gh, DXGI_FORMAT_R8G8_UNORM, true) ||
               !MakeTex(g.weights, gw, gh, DXGI_FORMAT_R8G8B8A8_UNORM, true) ||
               !MakeTex(g.smaa_out, gw, gh, kColor, true))) {
    return;
  }

  Frame fr = BeginFrame();

  const auto finish = [&](ID3D12Resource* picture, ID3D12Resource* target, D3D12_RESOURCE_STATES rest) {
    // 1. SMAA 1x on the guest output (guest size).
    ID3D12Resource* src = picture;
    uint32_t k[16] = {};
    if (smaa) {
      const float metrics[4] = {1.0f / gw, 1.0f / gh, float(gw), float(gh)};
      std::memcpy(k, metrics, sizeof(metrics));
      OwnPass(fr, g.edge.Get(), g.edges, fr.Table(src), k, true);
      OwnPass(fr, g.weight.Get(), g.weights,
              fr.Table(g.edges.res.Get(), g.area.res.Get(), g.search.res.Get()), k, true);
      OwnPass(fr, g.blend.Get(), g.smaa_out, fr.Table(src, g.weights.res.Get()), k, false);
      src = g.smaa_out.res.Get();
    }
    // 2. Upscale to the back-buffer size: EASU, or bilinear.
    std::memset(k, 0, sizeof(k));
    const D3D12_RESOURCE_DESC sd = src->GetDesc();
    if (easu) {
      FsrEasuCon(reinterpret_cast<AU1*>(&k[0]), reinterpret_cast<AU1*>(&k[4]),
                 reinterpret_cast<AU1*>(&k[8]), reinterpret_cast<AU1*>(&k[12]), AF1(gw), AF1(gh),
                 AF1(sd.Width), AF1(sd.Height), AF1(ow), AF1(oh));
      OwnPass(fr, g.easu.Get(), g.inter, fr.Table(src), k, false);
    } else {
      OwnPass(fr, g.bilinear.Get(), g.inter, fr.Table(src), k, false);
    }
    // 3. RCAS sharpening into the back buffer.
    std::memset(k, 0, sizeof(k));
    // A picture rebuilt by an upscaler is sharp already; the player's setting is meant for a stretched one.
    FsrRcasCon(reinterpret_cast<AU1*>(&k[0]),
               AF1(static_cast<float>(REXCVAR_GET(gowj_fsr_sharpness) + (rebuilt ? 1.5 : 0.0))));
    auto b = Transition(target, rest, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
    Pass(fr, g.rcas.Get(), target, ow, oh, fr.Table(g.inter.res.Get()), k, false);
    b = Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, rest);
    g.list->ResourceBarrier(1, &b);
  };
  finish(guest.Get(), back.Get(), D3D12_RESOURCE_STATE_PRESENT);
  // Frame generation tells the HUD from the world by the same picture without it, made in exactly the same way.
  if (g_made_up.load()) {
    static const auto plain = PluginFunction<ID3D12Resource* (*)(uint32_t, uint32_t)>("gowj_picture_without_hud");
    ID3D12Resource* p = plain ? plain(gw, gh) : nullptr;
    if (p && MakeTex(g.plain, ow, oh, desc.Format, true)) {
      finish(p, g.plain.res.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      g_plain_ready = true;
    }
  }
  if (!EndFrame(fr)) return;

  static std::atomic<uint32_t> last_mode{~0u};
  const uint32_t mode = (smaa ? 1u : 0u) | (easu ? 2u : 0u);
  if (last_mode.exchange(mode) != mode) {
    REXLOG_WARN("FSR active: {}{} {}x{} -> {}x{}, RCAS sharpness {:.2f} stops",
                smaa ? "SMAA + " : "", easu ? "EASU" : "bilinear", gw, gh, ow, oh,
                REXCVAR_GET(gowj_fsr_sharpness));
  }
}

// The overlay and menu go on top of whatever was drawn, with or without the pipeline above.
// The last step: the back buffer, whatever is in it by now, for a screen in HDR mode.
void ToHdr(IDXGISwapChain* sc) {
  static uint32_t tick = 0;
  static bool on = false;
  static float peak = 0.0f;
  std::lock_guard lock(g_state_mu);
  ComPtr<IDXGISwapChain3> sc3;
  if (!g.device || g.failed || FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) return;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  sc3->GetDesc1(&desc);
  if (tick++ % 60 == 0) {
    // Windows' HDR switch, the setting and the window's screen can all change while the game runs.
    bool now = false;
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIOutput6> output6;
    DXGI_OUTPUT_DESC1 screen{};
    if (REXCVAR_GET(gowj_hdr) && desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM && SUCCEEDED(sc3->GetContainingOutput(&output)) &&
        SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&screen))) {
      now = screen.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
      peak = screen.MaxLuminance;
    }
    const HRESULT hr = (now || on) ? sc3->SetColorSpace1(now ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) : S_OK;
    if (now != on) REXLOG_WARN("HDR {} (screen up to {:.0f} nits, 0x{:08X})", now ? "on" : "off", screen.MaxLuminance, uint32_t(hr));
    on = now && SUCCEEDED(hr);
  }
  static const auto want = PluginFunction<void (*)(bool)>("gowj_want_picture_without_hud");
  if (want) want(on);
  if (!on) return;
  if (!g.hdr) g.hdr = Pso(g_fsr_vs, sizeof(g_fsr_vs), g_hdr_ps, sizeof(g_hdr_ps), DXGI_FORMAT_R10G10B10A2_UNORM);
  ComPtr<ID3D12Resource> back;
  if (g.failed || FAILED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back))) ||
      !MakeTex(g.before_hdr, desc.Width, desc.Height, DXGI_FORMAT_R10G10B10A2_UNORM, true)) return;
  // Without an upscaler the game's picture always has its HUD on it. With one, no picture means a menu or a film.
  static const auto plain = PluginFunction<ID3D12Resource* (*)(uint32_t, uint32_t)>("gowj_picture_without_hud");
  ComPtr<ID3D12Resource> world;
  {
    std::lock_guard glock(g_guest_mu);
    if (plain) world = plain(g_guest_w, g_guest_h);
    if (!world && !GowjOverlayOpen() && rex::cvar::GetFlagByName("gowj_upscaler") == "off") world = g_guest;
  }
  const double paper = std::clamp(REXCVAR_GET(gowj_hdr_paper_white), 80.0, 500.0);
  const double most = REXCVAR_GET(gowj_hdr_peak) > 0.0 ? REXCVAR_GET(gowj_hdr_peak) : (peak > 0.0f ? peak : 1000.0f);
  uint32_t k[16] = {};
  const float c[4] = {float(desc.Width), float(desc.Height), float(paper), float(std::clamp(most, paper, 4000.0))};
  std::memcpy(k, c, sizeof(c));
  k[4] = world ? 1 : 0;
  Frame fr = BeginFrame();
  const auto convert = [&](ID3D12Resource* target, D3D12_RESOURCE_STATES rest) {
    ID3D12Resource* copy = g.before_hdr.res.Get();
    D3D12_RESOURCE_BARRIER b[2] = {Transition(target, rest, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                   Transition(copy, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
    g.list->ResourceBarrier(2, b);
    g.list->CopyResource(copy, target);
    b[0] = Transition(target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    b[1] = Transition(copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(2, b);
    Pass(fr, g.hdr.Get(), target, desc.Width, desc.Height, fr.Table(copy, world.Get()), k, false);
    b[0] = Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, rest);
    g.list->ResourceBarrier(1, b);
  };
  convert(back.Get(), D3D12_RESOURCE_STATE_PRESENT);
  if (g_plain_ready) convert(g.plain.res.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  EndFrame(fr);
}

void DrawOverlay(IDXGISwapChain* sc) {
  ComPtr<ID3D12CommandQueue> queue;
  {
    std::lock_guard lock(g_queue_mu);
    queue = g_chain_queue;
  }
  ComPtr<IDXGISwapChain3> sc3;
  if (queue && SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) rex::glue::OverlayRender(sc3.Get(), queue.Get());
}

#ifdef GOWJ_DEV_TOOLS
// Keys and mouse for test rigs: gowj_key.txt in GOWJ_HOME holds "k <virtual key>", "m <x> <y>" or "c <x> <y>",
// which go to the input driver: a window on a hidden desktop never has the focus SDL asks for.
void InjectInput() {
  static const std::string file = [] { const char* e = std::getenv("GOWJ_HOME"); return e ? std::string(e) + "\\gowj_key.txt" : std::string(); }();
  static uint32_t tick = 0;
  // gowj_mouse.txt holds "counts seconds": a mouse that moves that many raw counts a second, at 1000 reports.
  static const std::string mouse = file.empty() ? file : file.substr(0, file.size() - 7) + "mouse.txt";
  if (!file.empty() && tick % 10 == 5) {
    if (std::FILE* f = std::fopen(mouse.c_str(), "r")) {
      int speed = 0, seconds = 0;
      if (std::fscanf(f, "%d %d", &speed, &seconds) == 2)
        std::thread([speed, seconds] {
          double owed = 0;
          LARGE_INTEGER q, t0, t;
          QueryPerformanceFrequency(&q);
          QueryPerformanceCounter(&t0);
          double last = 0;
          timeBeginPeriod(1);
          for (;;) {
            Sleep(1);
            QueryPerformanceCounter(&t);
            const double now = double(t.QuadPart - t0.QuadPart) / double(q.QuadPart);
            if (now > seconds) break;
            owed += speed * (now - last);
            last = now;
            const int whole = int(owed);
            owed -= whole;
            if (whole) GowjTestInput('r', whole, 0);
          }
          timeEndPeriod(1);
        }).detach();
      std::fclose(f);
      DeleteFileA(mouse.c_str());
    }
  }
  if (file.empty() || ++tick % 10) return;
  std::FILE* f = std::fopen(file.c_str(), "r");
  if (!f) return;
  char kind = 0;
  int a = 0, b = 0;
  const int got = std::fscanf(f, "%c %d %d", &kind, &a, &b);
  std::fclose(f);
  DeleteFileA(file.c_str());
  if (got < 2) return;
  REXLOG_INFO("test input {} {} {}", kind, a, b);
  GowjTestInput(kind, a, b);
}

// Test rigs run the game on a hidden desktop, where no screen capture reaches. While gowj_shot.txt in
// GOWJ_HOME holds a number, that many consecutive presented frames are kept in memory and then written to
// GOWJ_HOME\\shots, so the capture does not disturb the order or the pace of the frames.
void DumpShot(IDXGISwapChain* sc) {
  static const std::string home = [] { const char* e = std::getenv("GOWJ_HOME"); return std::string(e ? e : ""); }();
  struct Shot {
    ComPtr<ID3D12Resource> rb;
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> cl;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format{};
  };
  static std::vector<Shot> shots;
  static ComPtr<ID3D12Fence> fence;
  static size_t taken = 0;
  static int index = 0;
  static uint32_t tick = 0;
  if (home.empty() || !g.queue) return;
  ComPtr<IDXGISwapChain3> sc3;
  ComPtr<ID3D12Resource> back;
  if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) ||
      FAILED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)))) return;
  const D3D12_RESOURCE_DESC d = back->GetDesc();
  ComPtr<ID3D12Device> dev;
  back->GetDevice(IID_PPV_ARGS(&dev));
  if (shots.empty()) {
    if (++tick % 20) return;
    const std::string trigger = home + "\\gowj_shot.txt";
    int count = 0;
    if (std::FILE* f = std::fopen(trigger.c_str(), "r")) {
      if (std::fscanf(f, "%d", &count) != 1) count = 0;
      std::fclose(f);
      DeleteFileA(trigger.c_str());
      CreateDirectoryA((home + "\\shots").c_str(), nullptr);
    }
    if (count <= 0) return;
    shots.resize(size_t(std::min(count, 400)));
    taken = 0;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) { shots.clear(); return; }
    for (Shot& s : shots) {
      UINT64 total = 0;
      dev->GetCopyableFootprints(&d, 0, 1, 0, &s.fp, nullptr, nullptr, &total);
      D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
      D3D12_RESOURCE_DESC bd{};
      bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
      bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      s.w = uint32_t(d.Width); s.h = d.Height; s.format = d.Format;
      if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.rb))) ||
          FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.al))) ||
          FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.al.Get(), nullptr, IID_PPV_ARGS(&s.cl)))) {
        shots.clear();
        return;
      }
    }
    return;  // the pictures start with the next present: making the buffers took a while
  }
  if (taken < shots.size()) {
    Shot& s = shots[taken++];
    if (s.w != d.Width || s.h != d.Height) { shots.clear(); return; }
    auto b = Transition(back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    s.cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION to{s.rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{back.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    to.PlacedFootprint = s.fp;
    s.cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    b = Transition(back.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    s.cl->ResourceBarrier(1, &b);
    s.cl->Close();
    ID3D12CommandList* lists[] = {s.cl.Get()};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(fence.Get(), taken);
    if (taken < shots.size()) return;
  }
  fence->SetEventOnCompletion(taken, nullptr);
  for (Shot& s : shots) {
    const uint8_t* px = nullptr;
    if (FAILED(s.rb->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&px))))) continue;
    std::vector<uint8_t> row(size_t(s.w) * 4);
    char name[32];
    std::snprintf(name, sizeof(name), "\\shots\\s%04d.bmp", index++);
    if (std::FILE* f = std::fopen((home + name).c_str(), "wb")) {
      BITMAPFILEHEADER fh{0x4D42, 54 + s.w * s.h * 4, 0, 0, 54};
      BITMAPINFOHEADER ih{40, LONG(s.w), -LONG(s.h), 1, 32, BI_RGB};
      std::fwrite(&fh, 14, 1, f);
      std::fwrite(&ih, 40, 1, f);
      for (uint32_t y = 0; y < s.h; ++y) {
        std::memcpy(row.data(), px + s.fp.Offset + size_t(y) * s.fp.Footprint.RowPitch, row.size());
        auto* v = reinterpret_cast<uint32_t*>(row.data());
        for (uint32_t x = 0; x < s.w; ++x) {
          const uint32_t p = v[x];
          if (s.format == DXGI_FORMAT_R10G10B10A2_UNORM) v[x] = ((p >> 2) & 0xFF) << 16 | ((p >> 12) & 0xFF) << 8 | ((p >> 22) & 0xFF);
          else if (s.format == DXGI_FORMAT_R8G8B8A8_UNORM) v[x] = (p & 0xFF00FF00) | (p & 0xFF) << 16 | (p >> 16 & 0xFF);
        }
        std::fwrite(row.data(), row.size(), 1, f);
      }
      std::fclose(f);
    }
    s.rb->Unmap(0, nullptr);
  }
  shots.clear();
}
#endif

void NoteHookEntered(const char* which) {
  static std::atomic<int> once{1};
  if (once.fetch_sub(1) > 0) {
    REXLOG_INFO("FSR {} hook reached by a swap chain", which);
  }
}

#ifdef GOWJ_DEV_TOOLS
void CountReal() {
  static uint32_t n = 0;
  static LARGE_INTEGER last{};
  if (++n % 600) return;
  LARGE_INTEGER t, f;
  QueryPerformanceCounter(&t);
  QueryPerformanceFrequency(&f);
  if (last.QuadPart) REXLOG_WARN("FRAMEGEN shown {:.1f} pictures a second", 600.0 * double(f.QuadPart) / double(t.QuadPart - last.QuadPart));
  last = t;
}
#endif

// Frame generation: the game presents to AMD's swap chain, which presents to the real one. Windows' class was hooked
// first and stays hooked, so both come here and each has its own original.
PresentFn g_made_present = nullptr;


HRESULT OurPresent(IDXGISwapChain* sc, UINT sync, UINT flags, PresentFn present) {
  if (flags & DXGI_PRESENT_TEST) return present(sc, sync, flags);
  Apply(sc);
  DrawOverlay(sc);
  ToHdr(sc);
#ifdef GOWJ_DEV_TOOLS
  InjectInput();
  if (!g_made_up.load()) DumpShot(sc);
#endif
  rex::glue::LatencyPresent(g.device.Get(), true);
  if (g_made_up.load()) {
    static const auto before = PluginFunction<void (*)(IDXGISwapChain*, ID3D12Resource*)>("gowj_framegen_present");
    if (before) before(sc, g_plain_ready ? g.plain.res.Get() : nullptr);
  }
  const HRESULT hr = present(sc, sync, flags);
  if (g_made_up.load()) {
    static const auto after = PluginFunction<void (*)()>("gowj_framegen_presented");
    if (after) after();
  }
#ifdef GOWJ_DEV_TOOLS
  GowjLatencyShown(g.queue.Get());
#endif
  rex::glue::LatencyPresent(nullptr, false);
  return hr;
}

HRESULT STDMETHODCALLTYPE HookMadePresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
  return OurPresent(sc, sync, flags, g_made_present);
}

// The real swap chain behind AMD's: nothing to do but, in tests, to look.
void RealPresent(IDXGISwapChain* sc, UINT flags) {
#ifdef GOWJ_DEV_TOOLS
  if (flags & DXGI_PRESENT_TEST) return;
  DumpShot(sc);
  CountReal();
#endif
}

HRESULT STDMETHODCALLTYPE HookPresentChain(IDXGISwapChain* sc, UINT sync, UINT flags) {
  NoteHookEntered("Present");
  if (g_made_up.load()) {
    RealPresent(sc, flags);
    return g_present(sc, sync, flags);
  }
  return OurPresent(sc, sync, flags, g_present);
}

HRESULT STDMETHODCALLTYPE HookPresent1Chain(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                            const DXGI_PRESENT_PARAMETERS* params) {
  NoteHookEntered("Present1");
  if (g_made_up.load()) {
    RealPresent(sc, flags);
    return g_present1(sc, sync, flags, params);
  }
  if (!(flags & DXGI_PRESENT_TEST)) {
    Apply(sc);
    DrawOverlay(sc);
  ToHdr(sc);
  }
#ifdef GOWJ_DEV_TOOLS
  if (!(flags & DXGI_PRESENT_TEST)) {
    InjectInput();
    DumpShot(sc);
  }
#endif
  if (flags & DXGI_PRESENT_TEST) return g_present1(sc, sync, flags, params);
  rex::glue::LatencyPresent(g.device.Get(), true);
  const HRESULT hr = g_present1(sc, sync, flags, params);
  rex::glue::LatencyPresent(nullptr, false);
  return hr;
}

bool PatchSlot(void** vtable, size_t index, void* hook, void** orig) {
  if (vtable[index] == hook) return true;  // already ours
  DWORD old = 0;
  if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &old)) return false;
  *orig = vtable[index];
  vtable[index] = hook;
  VirtualProtect(&vtable[index], sizeof(void*), old, &old);
  return true;
}

// Measured 11:46: the probe swap chain's vtable was patched, yet the
// runtime's Present never reached the hook - its swap chain uses another vtable.
// So the swap chain the runtime actually creates is patched at creation, through
// hooks on the factory it is created with.
void PatchSwapChainObject(IUnknown* obj, IUnknown* dev, const char* how, bool present_only = false) {
  if (!obj || g_probing.load()) return;
  // For D3D12 the CreateSwapChain* "device" argument IS the command queue the
  // chain presents on - the only reliable place to learn it.
  ComPtr<ID3D12CommandQueue> queue;
  if (dev && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&queue)))) {
    std::lock_guard lock(g_queue_mu);
    g_chain_queue = queue;
  }
  ComPtr<IDXGISwapChain1> sc;
  if (FAILED(obj->QueryInterface(IID_PPV_ARGS(&sc)))) return;
  void** vtable = *reinterpret_cast<void***>(present_only ? obj : sc.Get());
  if (present_only) {
    // AMD's Present1 goes on to its Present, so that one is enough.
    g_made_up.store(PatchSlot(vtable, 8, reinterpret_cast<void*>(&HookMadePresent), reinterpret_cast<void**>(&g_made_present)));
    REXLOG_INFO("FSR attached to the frame generation swap chain ({})", g_made_up.load());
    return;
  }
  const bool a = PatchSlot(vtable, 8, reinterpret_cast<void*>(&HookPresentChain),
                           reinterpret_cast<void**>(&g_present));
  const bool b = PatchSlot(vtable, 22, reinterpret_cast<void*>(&HookPresent1Chain),
                           reinterpret_cast<void**>(&g_present1));
  REXLOG_INFO("FSR attached to swap chain via {} (Present={} Present1={} queue={})", how, a, b,
              queue ? "captured" : "MISSING");
}

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*,
                                                      DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
                                                    const DXGI_SWAP_CHAIN_DESC1*,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
                                                    IDXGIOutput*, IDXGISwapChain1**);
using CreateForCompositionFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*,
                                                           const DXGI_SWAP_CHAIN_DESC1*,
                                                           IDXGIOutput*, IDXGISwapChain1**);
CreateSwapChainFn g_create_sc = nullptr;
CreateForHwndFn g_create_hwnd = nullptr;
CreateForCompositionFn g_create_comp = nullptr;

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* f, IUnknown* dev,
                                              DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
  const HRESULT hr = g_create_sc(f, dev, d, out);
  if (SUCCEEDED(hr) && out) PatchSwapChainObject(*out, dev, "CreateSwapChain");
  return hr;
}
HRESULT STDMETHODCALLTYPE HookCreateForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND w,
                                            const DXGI_SWAP_CHAIN_DESC1* d,
                                            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                            IDXGIOutput* o, IDXGISwapChain1** out) {
  // Frame generation brings its own swap chain, which comes back here for the real one.
  static thread_local bool inside = false;
  if (inside) {
    return g_create_hwnd(f, dev, w, d, fs, o, out);
  }
  HRESULT hr = E_FAIL;
  bool made_up = false;
  if (dev && d && out && !g_probing.load()) {
    using Create = bool (*)(IDXGIFactory2*, ID3D12CommandQueue*, HWND, const DXGI_SWAP_CHAIN_DESC1*, IDXGISwapChain1**);
    ComPtr<ID3D12CommandQueue> queue;
    HMODULE m = GetModuleHandleA("rexgpu-xenos.dll");
    const auto create = m ? reinterpret_cast<Create>(GetProcAddress(m, "gowj_framegen_create")) : nullptr;
    if (create && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&queue)))) {
      inside = true;
      made_up = create(f, queue.Get(), w, d, out);
      if (made_up) hr = S_OK;
      inside = false;
    }
  }
  if (FAILED(hr)) hr = g_create_hwnd(f, dev, w, d, fs, o, out);
  if (SUCCEEDED(hr) && out) PatchSwapChainObject(*out, dev, "CreateSwapChainForHwnd", made_up);
  return hr;
}
HRESULT STDMETHODCALLTYPE HookCreateForComposition(IDXGIFactory2* f, IUnknown* dev,
                                                   const DXGI_SWAP_CHAIN_DESC1* d,
                                                   IDXGIOutput* o, IDXGISwapChain1** out) {
  const HRESULT hr = g_create_comp(f, dev, d, o, out);
  if (SUCCEEDED(hr) && out) PatchSwapChainObject(*out, dev, "CreateSwapChainForComposition");
  return hr;
}

void PatchFactoryObject(IUnknown* obj) {
  ComPtr<IDXGIFactory2> f;
  if (!obj || FAILED(obj->QueryInterface(IID_PPV_ARGS(&f)))) return;
  void** vt = *reinterpret_cast<void***>(f.Get());
  // IDXGIFactory::CreateSwapChain 10, IDXGIFactory2::CreateSwapChainForHwnd 15,
  // IDXGIFactory2::CreateSwapChainForComposition 24.
  PatchSlot(vt, 10, reinterpret_cast<void*>(&HookCreateSwapChain),
            reinterpret_cast<void**>(&g_create_sc));
  PatchSlot(vt, 15, reinterpret_cast<void*>(&HookCreateForHwnd),
            reinterpret_cast<void**>(&g_create_hwnd));
  PatchSlot(vt, 24, reinterpret_cast<void*>(&HookCreateForComposition),
            reinterpret_cast<void**>(&g_create_comp));
}

using CreateFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
CreateFactory2Fn g_real_factory2 = nullptr;
CreateFactory1Fn g_real_factory1 = nullptr;

HRESULT WINAPI HookCreateDXGIFactory2(UINT flags, REFIID riid, void** out) {
  const HRESULT hr = g_real_factory2(flags, riid, out);
  if (SUCCEEDED(hr) && out) PatchFactoryObject(static_cast<IUnknown*>(*out));
  return hr;
}
HRESULT WINAPI HookCreateDXGIFactory1(REFIID riid, void** out) {
  const HRESULT hr = g_real_factory1(riid, out);
  if (SUCCEEDED(hr) && out) PatchFactoryObject(static_cast<IUnknown*>(*out));
  return hr;
}

// Rewrites `module`'s import of dxgi.dll!`name` to `hook`; returns whether found.
bool PatchImport(HMODULE module, const char* name, void* hook) {
  if (!module) return false;
  auto* base = reinterpret_cast<uint8_t*>(module);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) return false;
  for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
       imp->Name; ++imp) {
    if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), "dxgi.dll") != 0) continue;
    auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
    auto* orig = reinterpret_cast<IMAGE_THUNK_DATA*>(
        base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
    for (; orig->u1.AddressOfData; ++orig, ++thunk) {
      if (IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal)) continue;
      auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + orig->u1.AddressOfData);
      if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), name) != 0) continue;
      DWORD old = 0;
      VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
      thunk->u1.Function = reinterpret_cast<ULONG_PTR>(hook);
      VirtualProtect(&thunk->u1.Function, sizeof(void*), old, &old);
      return true;
    }
  }
  return false;
}

}  // namespace

// The graphics thread has finished a picture and sent off its commands.
extern "C" void GowjFrameGenReady() {
  if (!g_made_up.load()) return;
  static const auto ready = PluginFunction<void (*)()>("gowj_framegen_ready");
  if (ready) ready();
}

extern "C" void GowjFsrNoteGuestOutput(ID3D12Resource* resource, uint32_t width,
                                       uint32_t height) {
  std::lock_guard lock(g_guest_mu);
  if (g_guest.Get() != resource || g_guest_w != width || g_guest_h != height) {
    static std::atomic<int> budget{4};
    if (budget.fetch_sub(1) > 0 && resource) {
      const D3D12_RESOURCE_DESC d = resource->GetDesc();
      REXLOG_INFO("FSR guest output {}x{} (texture {}x{} format {})", width, height,
                  d.Width, d.Height, static_cast<int>(d.Format));
    }
  }
  g_guest = resource;
  g_guest_w = width;
  g_guest_h = height;
}

namespace rex::glue {

void InstallFsr() {
  static bool done = false;
  if (done) return;
  done = true;
  // Throwaway D3D12 device + swap chain, only to read DXGI's swap-chain vtable
  // (shared by every swap chain of this implementation, including the runtime's).
  HMODULE d3d12 = LoadLibraryA("d3d12.dll");
  HMODULE dxgi = LoadLibraryA("dxgi.dll");
  using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  using CreateFactoryFn = HRESULT(WINAPI*)(UINT, REFIID, void**);
  auto create_device = d3d12 ? reinterpret_cast<CreateDeviceFn>(
                                   GetProcAddress(d3d12, "D3D12CreateDevice"))
                             : nullptr;
  auto create_factory = dxgi ? reinterpret_cast<CreateFactoryFn>(
                                   GetProcAddress(dxgi, "CreateDXGIFactory2"))
                             : nullptr;
  if (!create_device || !create_factory) {
    REXLOG_WARN("FSR: d3d12/dxgi entry points missing, not installed");
    return;
  }
  // Attach to the swap chain the runtime really creates: hook factory creation
  // in each module that may create the presenter's factory.
  g_real_factory2 = reinterpret_cast<CreateFactory2Fn>(GetProcAddress(dxgi, "CreateDXGIFactory2"));
  g_real_factory1 = reinterpret_cast<CreateFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
  int imports = 0;
  const HMODULE modules[] = {GetModuleHandleA("rexruntime.dll"),
                             GetModuleHandleA("rexgpu-xenos.dll"), GetModuleHandleA(nullptr)};
  for (HMODULE m : modules) {
    imports += PatchImport(m, "CreateDXGIFactory2", reinterpret_cast<void*>(&HookCreateDXGIFactory2));
    imports += PatchImport(m, "CreateDXGIFactory1", reinterpret_cast<void*>(&HookCreateDXGIFactory1));
  }
  REXLOG_INFO("FSR factory import hooks installed: {}", imports);
  ComPtr<ID3D12Device> device;
  ComPtr<IDXGIFactory2> factory;
  if (FAILED(create_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
      FAILED(create_factory(0, IID_PPV_ARGS(&factory)))) {
    REXLOG_WARN("FSR: throwaway device/factory failed, not installed");
    return;
  }
  PatchFactoryObject(factory.Get());  // shared factory vtable, as a backstop
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
  HWND hwnd = CreateWindowExW(0, L"STATIC", L"gowj_fsr_probe", WS_OVERLAPPED, 0, 0, 8, 8,
                              nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  DXGI_SWAP_CHAIN_DESC1 sd{};
  sd.Width = 8;
  sd.Height = 8;
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = 2;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> sc;
  g_probing = true;
  HRESULT hr = queue ? factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr,
                                                       nullptr, &sc)
                     : E_FAIL;
  g_probing = false;
  if (SUCCEEDED(hr)) {
    void** vtable = *reinterpret_cast<void***>(sc.Get());
    // IDXGISwapChain::Present is slot 8, IDXGISwapChain1::Present1 is slot 22.
    const bool a = PatchSlot(vtable, 8, reinterpret_cast<void*>(&HookPresentChain),
                             reinterpret_cast<void**>(&g_present));
    const bool b = PatchSlot(vtable, 22, reinterpret_cast<void*>(&HookPresent1Chain),
                             reinterpret_cast<void**>(&g_present1));
    REXLOG_INFO("FSR present hooks installed (Present={} Present1={})", a, b);
  } else {
    REXLOG_WARN("FSR: probe swap chain failed hr={:08x}, not installed",
                static_cast<uint32_t>(hr));
  }
  sc.Reset();
  if (hwnd) DestroyWindow(hwnd);
}

}  // namespace rex::glue
