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
#include "gowj_aim.h"

#include "gowj_latency.h"
#ifdef GOWJ_DEV_TOOLS
struct ID3D12CommandQueue;
extern "C" void GowjLatencyShown(ID3D12CommandQueue* queue);
#endif
#include "gowj_overlay.h"
#include "gowj_photo.h"

#include <windows.h>
#include <d3d12.h>
#include <mmsystem.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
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

constexpr UINT kFrames = 8;  // two a picture with HDR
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
  Tex inter, edges, weights, smaa_out, area, search, before_hdr;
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

// Render-target pass on one of the own textures (kept in PIXEL_SHADER_RESOURCE).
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

std::atomic<int> g_making{0};  // frame generation: the most pictures there can be between two frames, 0 = off
bool MakingUp() { return g_making.load() > 0; }

// The plugin makes the pictures (DLSS or FSR), the timing is done here. They are made and presented on a queue of their own: on the game's queue a
// present would wait behind the drawing of the next frame, and all of them would come out at once. Only that queue may
// touch the window's own images, so the game gets stand-ins for them (HookGetBuffer).
//
// The window's thread has the pictures made and goes straight back to the game's next frame. A thread of its own shows them
// on an even beat. With one thread for both, the game was stopped and let go in bursts: its frames were drawn at uneven
// moments and shown at even ones, and every movement stuttered however many pictures there were.
struct Lists {  // command lists of one thread
  D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  ComPtr<ID3D12CommandQueue> queue;
  static constexpr UINT kCount = 16;
  ComPtr<ID3D12Fence> done;
  UINT64 value = 0;
  ComPtr<ID3D12CommandAllocator> alloc[kCount];
  ComPtr<ID3D12GraphicsCommandList> list;
  UINT64 list_done[kCount] = {};
  UINT next = 0;
  HANDLE event = nullptr;
#ifdef GOWJ_DEV_TOOLS
  struct Time {
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> back;
    UINT64* ticks = nullptr;
    UINT64 rate = 1;
    double sum = 0;
    int n = 0;
  } time;
#endif
};
struct Show {  // one frame of the game with the pictures that go before it
  ComPtr<IDXGISwapChain3> chain;
  ID3D12Resource* pictures[4] = {};
  int count = 0;     // made-up ones
  UINT64 made = 0;   // when the first picture is there (make.done)
  UINT sync = 0, flags = 0;
  uint64_t frame = 0;                // for the aim
  uint64_t mark = 0;                 // for the latency marks
  ID3D12Resource* plain = nullptr;   // the last picture without the HUD, when the made-up ones have none either
  bool turn = false;                 // to the newest aim
  uint64_t id = 0;                   // the frame's number in the plugin
  int64_t handed = 0;                // when the game was done with it
  int64_t waited = 0;                // how long it then had to wait for the showing thread
  int64_t begun = 0;                 // the moment the frame stands for: when the game read its input
  UINT64 copied = 0, made_all = 0;   // make.done: the frame itself, and all its made-up pictures
};
struct Made {
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12Fence> painted;  // signalled by the game's queue
  UINT64 painted_value = 0;
  Lists make, turning, show;
  HANDLE timer = nullptr;
  static constexpr UINT kSets = 3;  // frames between the game and the screen
  Tex made[kSets][3];
  Tex finished[kSets];    // copies of the finished frames, so that the game gets its stand-ins back
  UINT set = 0;
  Tex plain[3];           // the stand-ins without the HUD
  Tex composed;           // the showing thread's
  Tex clean[kSets];       // the same without the HUD
  std::atomic<uint64_t> latency_frame[8] = {};  // by the plugin's number of a frame: what the latency code calls it
  std::vector<ComPtr<ID3D12Resource>> stand_ins;
  UINT64 stand_in_read[8] = {};  // make.done when the newest list that reads it is through
  UINT current = 0;

  std::mutex mu;
  std::condition_variable changed;
  std::deque<Show> waiting;
  int unfinished = 0;     // waiting or being shown
  UINT64 last_copy = 0;   // show.done after the newest finished frame
  HRESULT result = S_OK;  // of the newest present
};
Made& g_made = *new Made;  // never destroyed: the showing thread uses it to the end
std::atomic<uint32_t> g_pictures{0};  // shown on the screen, for the frame rate counter
using GetBufferFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using CurrentFn = UINT(STDMETHODCALLTYPE*)(IDXGISwapChain3*);
GetBufferFn g_get_buffer = nullptr;
CurrentFn g_current = nullptr;
std::atomic<int64_t> g_frame_ticks{0};    // the time between two of the game's frames, smoothed

int64_t Ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
int64_t TicksPerSecond() {
  static const int64_t f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v.QuadPart; }();
  return f;
}
ID3D12Resource* g_plain = nullptr;   // the picture about to be presented without the HUD

template <typename T>
T PluginFunction(const char* name) {
  HMODULE m = GetModuleHandleA("rexgpu-xenos.dll");
  return m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
}

void Apply(IDXGISwapChain* sc) {
  g_plain = nullptr;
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
  if (MakingUp()) {
    static const auto plain = PluginFunction<ID3D12Resource* (*)(uint32_t, uint32_t)>("gowj_picture_without_hud");
    ID3D12Resource* p = plain ? plain(gw, gh) : nullptr;
    Tex& t = g_made.plain[g_made.current];
    if (p && MakeTex(t, ow, oh, desc.Format, true)) {
      finish(p, t.res.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      g_plain = t.res.Get();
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
bool g_hdr_on = false;
bool HdrIsOn() { return g_hdr_on; }

// The last step: the back buffer, whatever is in it by now, for a screen in HDR mode.
void ToHdr(IDXGISwapChain* sc) {
  static uint32_t tick = 0;
  bool& on = g_hdr_on;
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
    if (REXCVAR_GET(gowj_hdr) && desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
      if (SUCCEEDED(sc3->GetContainingOutput(&output)) && SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&screen))) {
        now = screen.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        peak = screen.MaxLuminance;
      } else {
        now = on;  // after a change of the screens Windows has no answer at times: that is not "off"
      }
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
  if (g_plain) convert(g_plain, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  EndFrame(fr);
}

void PhotoAndOverlay(IDXGISwapChain* sc) {
  ComPtr<ID3D12CommandQueue> queue;
  {
    std::lock_guard lock(g_queue_mu);
    queue = g_chain_queue;
  }
  ComPtr<IDXGISwapChain3> sc3;
  if (queue && SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) {
    rex::glue::PhotoPresent(sc3.Get(), queue.Get());
    rex::glue::OverlayRender(sc3.Get(), queue.Get());
  }
}

#ifdef GOWJ_DEV_TOOLS
// Keys and mouse for test rigs: gowj_key.txt in GOWJ_HOME holds "k <virtual key>", "m <x> <y>" or "c <x> <y>",
// which go to the input driver: a window on a hidden desktop never has the focus SDL asks for.
void InjectInput(IDXGISwapChain* sc) {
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
            // GOWJ_SWING=1: to and fro, as when looking around, instead of always the same way.
            static const bool swing = std::getenv("GOWJ_SWING") != nullptr;
            owed += speed * (now - last) * (swing ? std::sin(now * 7) : 1.0);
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
  if (kind == 's') {  // s <width> <height>: the window's size
    DXGI_SWAP_CHAIN_DESC d{};
    if (SUCCEEDED(sc->GetDesc(&d))) SetWindowPos(GetAncestor(d.OutputWindow, GA_ROOT), nullptr, 0, 0, a, b, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    return;
  }
  GowjTestInput(kind, a, b);
}

// Test rigs run the game on a hidden desktop, where no screen capture reaches. While gowj_shot.txt in
// GOWJ_HOME holds a number, that many consecutive presented frames are kept in memory and then written to
// GOWJ_HOME\\shots, so the capture does not disturb the order or the pace of the frames.
void DumpShot(IDXGISwapChain* sc, ID3D12CommandQueue* on = nullptr) {
  static const std::string home = [] { const char* e = std::getenv("GOWJ_HOME"); return std::string(e ? e : ""); }();
  struct Shot {
    ComPtr<ID3D12Resource> rb;
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> cl;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format{};
    int64_t at = 0;
  };
  // GOWJ_SHOT_BOX=x,y,w,h copies only that part: whole 4K pictures hold the game up.
  static const std::array<int, 4> box = [] {
    std::array<int, 4> b{};
    if (const char* e = std::getenv("GOWJ_SHOT_BOX")) std::sscanf(e, "%d,%d,%d,%d", &b[0], &b[1], &b[2], &b[3]);
    return b;
  }();
  static std::vector<Shot> shots;
  static ComPtr<ID3D12Fence> fence;
  static size_t taken = 0;
  static bool taking = false;
  // Making the buffers takes seconds: GOWJ_SHOT_KEEP=<number> makes them once, while the game loads.
  static const int keep = [] { const char* e = std::getenv("GOWJ_SHOT_KEEP"); return e ? std::atoi(e) : 0; }();
  static int index = 0;
  static uint32_t tick = 0;
  static UINT64 signaled = 0;
  if (home.empty() || !g.queue) return;
  ComPtr<IDXGISwapChain3> sc3;
  ComPtr<ID3D12Resource> back;
  if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) ||
      FAILED(on ? g_get_buffer(sc, g_current(sc3.Get()), IID_PPV_ARGS(&back)) : sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)))) return;
  D3D12_RESOURCE_DESC d = back->GetDesc();
  if (box[2]) {
    d.Width = std::min<UINT64>(d.Width - box[0], box[2]);
    d.Height = std::min<UINT>(d.Height - box[1], box[3]);
  }
  ComPtr<ID3D12Device> dev;
  back->GetDevice(IID_PPV_ARGS(&dev));
  if (!taking) {
    if (++tick % 20) return;
    if (!shots.empty() && (shots[0].w != d.Width || shots[0].h != d.Height)) shots.clear();
    const std::string trigger = home + "\\gowj_shot.txt";
    int count = 0;
    if (std::FILE* f = std::fopen(trigger.c_str(), "r")) {
      if (std::fscanf(f, "%d", &count) != 1) count = 0;
      std::fclose(f);
      DeleteFileA(trigger.c_str());
      CreateDirectoryA((home + "\\shots").c_str(), nullptr);
    }
    if (count > 0 && !shots.empty()) {
      taken = 0;
      taking = true;
      return;
    }
    if (count <= 0 && !(keep && shots.empty() && tick > 300)) return;
    shots.resize(size_t(std::min(std::max(count, keep), 400)));
    taken = 0;
    taking = count > 0;
    signaled = 0;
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
        taking = false;
        return;
      }
      if (keep) s.cl->Close();
    }
    return;  // the pictures start with the next present: making the buffers took a while
  }
  if (taken < shots.size()) {
    Shot& s = shots[taken++];
    if (s.w != d.Width || s.h != d.Height) { shots.clear(); taking = false; return; }
    if (keep) {
      s.al->Reset();
      s.cl->Reset(s.al.Get(), nullptr);
    }
    auto b = Transition(back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    s.cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION to{s.rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{back.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    to.PlacedFootprint = s.fp;
    const D3D12_BOX part{UINT(box[0]), UINT(box[1]), 0, UINT(box[0] + d.Width), UINT(box[1] + d.Height), 1};
    s.cl->CopyTextureRegion(&to, 0, 0, 0, &from, &part);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    s.at = now.QuadPart;
    b = Transition(back.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    s.cl->ResourceBarrier(1, &b);
    s.cl->Close();
    ID3D12CommandList* lists[] = {s.cl.Get()};
    if (!on) on = g.queue.Get();
    on->ExecuteCommandLists(1, lists);
    on->Signal(fence.Get(), ++signaled);
    if (taken < shots.size()) return;
  }
  fence->SetEventOnCompletion(signaled, nullptr);
  // GOWJ_SHOT_DIV=2 or 4 keeps every second or fourth pixel average, so that long series fit on the disk quickly.
  static const uint32_t div = [] { const char* e = std::getenv("GOWJ_SHOT_DIV"); return uint32_t(std::max(1, e ? std::atoi(e) : 1)); }();
  const int first = index;
  index += int(shots.size());
  if (std::FILE* f = std::fopen((home + "\\shots\\times.txt").c_str(), "w")) {
    LARGE_INTEGER per;
    QueryPerformanceFrequency(&per);
    for (const Shot& s : shots) std::fprintf(f, "%.3f\n", double(s.at - shots[0].at) * 1000 / double(per.QuadPart));
    std::fclose(f);
  }
  std::atomic<size_t> next{0};
  std::vector<std::thread> writers;
  for (int t = 0; t < 8; ++t)
    writers.emplace_back([&] {
      std::vector<uint8_t> all;
      for (size_t i; (i = next.fetch_add(1)) < shots.size();) {
        Shot& s = shots[i];
        const uint8_t* px = nullptr;
        if (FAILED(s.rb->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&px))))) continue;
        const uint32_t w = s.w / div, h = s.h / div;
        all.resize(size_t(w) * h * 4);
        auto* out = reinterpret_cast<uint32_t*>(all.data());
        for (uint32_t y = 0; y < h; ++y)
          for (uint32_t x = 0; x < w; ++x) {
            uint32_t r = 0, g8 = 0, b8 = 0;
            for (uint32_t j = 0; j < div; ++j) {
              const auto* v = reinterpret_cast<const uint32_t*>(px + s.fp.Offset + size_t(y * div + j) * s.fp.Footprint.RowPitch) + x * div;
              for (uint32_t k = 0; k < div; ++k) {
                const uint32_t p = v[k];
                if (s.format == DXGI_FORMAT_R10G10B10A2_UNORM) r += (p >> 2) & 0xFF, g8 += (p >> 12) & 0xFF, b8 += (p >> 22) & 0xFF;
                else if (s.format == DXGI_FORMAT_R8G8B8A8_UNORM) r += p & 0xFF, g8 += (p >> 8) & 0xFF, b8 += (p >> 16) & 0xFF;
                else b8 += p & 0xFF, g8 += (p >> 8) & 0xFF, r += (p >> 16) & 0xFF;
              }
            }
            const uint32_t n = div * div;
            *out++ = 0xFF000000u | (r / n) << 16 | (g8 / n) << 8 | (b8 / n);
          }
        s.rb->Unmap(0, nullptr);
        char name[32];
        std::snprintf(name, sizeof(name), "\\shots\\s%04d.bmp", first + int(i));
        if (std::FILE* f = std::fopen((home + name).c_str(), "wb")) {
          BITMAPFILEHEADER fh{0x4D42, 54 + w * h * 4, 0, 0, 54};
          BITMAPINFOHEADER ih{40, LONG(w), -LONG(h), 1, 32, BI_RGB};
          std::fwrite(&fh, 14, 1, f);
          std::fwrite(&ih, 40, 1, f);
          std::fwrite(all.data(), all.size(), 1, f);
          std::fclose(f);
        }
      }
    });
  for (std::thread& t : writers) t.join();
  taking = false;
  if (!keep) shots.clear();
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

void SleepUntil(int64_t when) {
  for (;;) {
    const int64_t left = when - Ticks();
    if (left <= 0) return;
    const int64_t hundred_ns = left * 10000000 / TicksPerSecond();
    if (hundred_ns < 5000) {
      YieldProcessor();
      continue;
    }
    LARGE_INTEGER due;
    due.QuadPart = -std::min<int64_t>(hundred_ns - 4000, 10000);
    SetWaitableTimer(g_made.timer, &due, 0, nullptr, nullptr, FALSE);
    WaitForSingleObject(g_made.timer, 20);
  }
}

std::atomic<double> g_hertz{0};  // the refresh rate of the screen the game is on, 0 when unknown
void ShowPictures();

bool MadeReady() {
  Made& m = g_made;
  if (m.show.list) return true;
  if (!g.device || !m.queue) return false;
  if (FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m.painted)))) return false;
  m.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!m.timer) m.timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
  // Turning a picture must not wait behind the making of the next ones, nor behind the game's drawing: up to 15 ms. The card's
  // compute queue goes on beside both. Only the screen's own queue may write to its buffers.
  m.turning.type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  m.show.queue = m.queue;
  for (Lists* l : {&m.make, &m.turning, &m.show}) {
    const D3D12_COMMAND_QUEUE_DESC qd{l->type, D3D12_COMMAND_QUEUE_PRIORITY_HIGH};
    if (!l->queue && FAILED(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&l->queue)))) return false;
    for (auto& a : l->alloc)
      if (FAILED(g.device->CreateCommandAllocator(l->type, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&l->done)))) return false;
    l->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(g.device->CreateCommandList(0, l->type, l->alloc[0].Get(), nullptr, IID_PPV_ARGS(&l->list)))) return false;
    l->list->Close();
  }
  std::thread(ShowPictures).detach();
  return true;
}

// Waits on the thread that owns `mine` until `of` has come to `value`.
void MadeWait(Lists& mine, Lists& of, UINT64 value) {
  if (!value || of.done->GetCompletedValue() >= value) return;
  of.done->SetEventOnCompletion(value, mine.event);
  WaitForSingleObject(mine.event, 1000);
}

#ifdef GOWJ_DEV_TOOLS
// Test: how long the card works on the lists of each kind.
void CardTime(Lists& l, bool begin) {
  Lists::Time& t = l.time;
  if (!t.heap) {
    D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Lists::kCount * 2, 0};
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, Lists::kCount * 16, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(g.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&t.heap))) ||
        FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.back)))) return;
    l.queue->GetTimestampFrequency(&t.rate);
    t.back->Map(0, nullptr, reinterpret_cast<void**>(&t.ticks));
  }
  if (begin) {
    if (l.list_done[l.next]) t.sum += double(t.ticks[l.next * 2 + 1] - t.ticks[l.next * 2]) * 1000 / double(t.rate), ++t.n;
    if (t.n == 600) {
      REXLOG_WARN("CARD {} lists: {:.2f} ms each", l.type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "turning" : &l == &g_made.show ? "copying" : "making", t.sum / t.n);
      t.sum = 0, t.n = 0;
    }
  }
  l.list->EndQuery(t.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, l.next * 2 + !begin);
  if (!begin) l.list->ResolveQueryData(t.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, l.next * 2, 2, t.back.Get(), l.next * 16);
}
#endif
ID3D12GraphicsCommandList* MadeBegin(Lists& l) {
  l.next = (l.next + 1) % Lists::kCount;
  MadeWait(l, l, l.list_done[l.next]);
  l.alloc[l.next]->Reset();
  l.list->Reset(l.alloc[l.next].Get(), nullptr);
#ifdef GOWJ_DEV_TOOLS
  CardTime(l, true);
#endif
  return l.list.Get();
}

void MadeSend(Lists& l) {
#ifdef GOWJ_DEV_TOOLS
  CardTime(l, false);
#endif
  l.list->Close();
  ID3D12CommandList* lists[] = {l.list.Get()};
  l.queue->ExecuteCommandLists(1, lists);
  l.queue->Signal(l.done.Get(), ++l.value);
  l.list_done[l.next] = l.value;
}

// Everything handed over has been shown. For the window's thread.
void MadeIdle() {
  Made& m = g_made;
  if (!m.show.list) return;
  {
    std::unique_lock lock(m.mu);
    m.changed.wait_for(lock, std::chrono::seconds(2), [&] { return m.unfinished == 0; });
  }
  MadeWait(m.make, m.make, m.make.value);
  MadeWait(m.make, m.show, m.last_copy);
}

// A texture both queues may use, resting in the common state.
bool MadeTex(Tex& t, UINT w, UINT h, DXGI_FORMAT format, bool written) {
  if (t.res && t.w == w && t.h == h && t.fmt == format) return true;
  MadeIdle();
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = d.MipLevels = 1;
  d.Format = format;
  d.SampleDesc.Count = 1;
  d.Flags = written ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
  t.res.Reset();
  if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t.res)))) return false;
  t.w = w;
  t.h = h;
  t.fmt = format;
  return true;
}

HRESULT STDMETHODCALLTYPE HookGetBuffer(IDXGISwapChain* sc, UINT index, REFIID id, void** out) {
  if (!MakingUp()) return g_get_buffer(sc, index, id, out);
  Made& m = g_made;
  if (m.stand_ins.empty()) {
    ComPtr<ID3D12Resource> real;
    ComPtr<ID3D12Device> device;
    DXGI_SWAP_CHAIN_DESC d{};
    HRESULT hr = g_get_buffer(sc, 0, IID_PPV_ARGS(&real));
    if (SUCCEEDED(hr)) hr = real->GetDevice(IID_PPV_ARGS(&device));
    if (SUCCEEDED(hr)) hr = sc->GetDesc(&d);
    if (FAILED(hr)) return hr;
    D3D12_RESOURCE_DESC rd = real->GetDesc();
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    std::vector<ComPtr<ID3D12Resource>> made(d.BufferCount);
    for (auto& r : made)
      if (FAILED(hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&r)))) return hr;
    m.stand_ins = std::move(made);
    m.current = 0;
  }
  return index < m.stand_ins.size() ? m.stand_ins[index]->QueryInterface(id, out) : DXGI_ERROR_INVALID_CALL;
}

UINT STDMETHODCALLTYPE HookCurrent(IDXGISwapChain3* sc) {
  return MakingUp() ? g_made.current : g_current(sc);
}

// Turns a picture of `s` to the newest aim and lays the HUD over it. Returns the picture to show.
ID3D12Resource* TurnPicture(ID3D12GraphicsCommandList* list, ID3D12Resource* from, const Show& s, double before, bool real, int64_t due) {
  static const auto camera = PluginFunction<bool (*)(uint64_t, float*)>("gowj_framegen_camera");
  static const auto turn = PluginFunction<bool (*)(ID3D12GraphicsCommandList*, uint64_t, const float*, ID3D12Resource*, ID3D12Resource*, ID3D12Resource*, ID3D12Resource*)>("gowj_framegen_turn");
  Made& m = g_made;
  float vp[16], move[16];
  if (!camera || !turn || !camera(s.id, vp)) return from;
  const bool moved = s.turn && rex::glue::AimTurn(s.frame, vp, before, double(due) / double(TicksPerSecond()), move);
  if (real && !moved) return from;
  ID3D12Resource* with_hud = s.pictures[s.count];
  ID3D12Resource* color = real ? s.plain : from;
  const auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  D3D12_RESOURCE_BARRIER b[4] = {Transition(m.composed.res.Get(), D3D12_RESOURCE_STATE_COMMON, uav),
                                 Transition(with_hud, D3D12_RESOURCE_STATE_COMMON, srv), Transition(s.plain, D3D12_RESOURCE_STATE_COMMON, srv)};
  UINT n = 3;
  if (!real) b[n++] = Transition(from, D3D12_RESOURCE_STATE_COMMON, srv);
  list->ResourceBarrier(n, b);
  const bool done = turn(list, s.id, moved ? move : nullptr, color, with_hud, s.plain, m.composed.res.Get());
  for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
  list->ResourceBarrier(n, b);
  return done ? m.composed.res.Get() : from;
}

void ToBackBuffer(IDXGISwapChain3* sc, ID3D12GraphicsCommandList* list, ID3D12Resource* from) {
  ComPtr<ID3D12Resource> back;
  if (FAILED(g_get_buffer(sc, g_current(sc), IID_PPV_ARGS(&back)))) return;
  D3D12_RESOURCE_BARRIER b[2] = {Transition(from, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                 Transition(back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
  list->ResourceBarrier(2, b);
  list->CopyResource(back.Get(), from);
  for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
  list->ResourceBarrier(2, b);
}

#ifdef GOWJ_DEV_TOOLS
// Tests: how evenly the pictures come, in fractions of the time between two of the game's frames.
void NotePace(int place, int count) {
  static int64_t last = 0;
  static double sum[4] = {}, square[4] = {};
  static uint32_t n[4] = {};
  const int64_t now = Ticks();
  const double ms = double(now - last) * 1000.0 / double(TicksPerSecond());
  last = now;
  if (ms > 100) return;
  sum[place] += ms;
  square[place] += ms * ms;
  if (++n[place] < 600 || place != count) return;
  std::string text;
  for (int i = 0; i <= count; ++i) {
    const double mean = sum[i] / std::max(1u, n[i]);
    char b[64];
    std::snprintf(b, sizeof b, " %.2f +-%.2f", mean, std::sqrt(std::max(0.0, square[i] / std::max(1u, n[i]) - mean * mean)));
    text += b;
    sum[i] = square[i] = 0;
    n[i] = 0;
  }
  REXLOG_WARN("DLSSG pace, ms before each of the {} pictures of a frame:{}", count + 1, text);
}
#endif

bool HdrIsOn();

// The showing thread.
void ShowPictures() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  Made& m = g_made;
  int64_t last = 0;        // when the newest picture was due
  // What reaches the screen, for the log.
  struct {
    int64_t since = 0, shown = 0;
    int frames = 0, made = 0, shown_made = 0, late = 0, apart = 0;
    double behind = 0, most_behind = 0, sum = 0, square = 0;
    DXGI_FRAME_STATISTICS screen{};
  } log;
  int64_t last_begun = 0;  // the moment its frame stands for
  double behind = 0, need = 0, typical = 0;
  constexpr size_t kRecent = 72;
  std::array<double, kRecent> recent{};  // how long the last frames took from their moment until they could be shown
  size_t frames = 0;
  for (;;) {
    Show s;
    HRESULT hr = S_OK;
    {
      std::unique_lock lock(m.mu);
      m.changed.wait(lock, [&] { return !m.waiting.empty(); });
      s = std::move(m.waiting.front());
      m.waiting.pop_front();
    }
    if (s.count) MadeWait(m.show, m.make, s.made);
    // Every frame shows the world as it was at one moment, and the frames of a game are never equally far apart. So the pictures
    // go on the screen as far apart as the moments they show, all the same time behind them. On an even beat instead, a turn
    // would speed up and slow down with every frame. `behind` is as short as the slowest of the last frames allows.
    const int64_t now = Ticks(), second = TicksPerSecond();
    const int n = s.count + 1;
    double length = 0;
    if (s.count) {
      length = double(s.begun - last_begun);
      if (!s.begun || !last_begun || length <= 0 || length > double(second) / 10) {  // the start, or a pause
        length = std::clamp(double(g_frame_ticks.load(std::memory_order_relaxed)), double(second) / 1000, double(second) / 20);
        if (!s.begun) s.begun = now - int64_t(behind);
      }
      typical += (length - typical) * (typical > 0 ? 0.1 : 1.0);
      // The first made-up picture comes that much before the frame itself. Time spent waiting for this thread is not needed, it
      // is what too long a delay causes, and a hitch is shown late rather than making everything after it late.
      const double most = 1.0 - 1.0 / n;
      recent[frames++ % kRecent] = double(now - s.begun - s.waited) + length * most;
      std::array<double, kRecent> sorted = recent;
      const auto place = [&](size_t percent) {
        const size_t have = std::min<size_t>(frames, kRecent), at = have * percent / 100;
        std::nth_element(sorted.begin(), sorted.begin() + ptrdiff_t(at), sorted.begin() + ptrdiff_t(have));
        return sorted[at];
      };
      // A hitch leaves a few late frames behind it. They must not make all that follow late as well.
      need = std::min(place(88), 1.4 * place(50));
      const double wanted = std::min(need + double(second) / 2000, double(second) * 0.12);
      behind = behind == 0 ? wanted : behind + std::clamp(wanted - behind, -std::max(0.05 * typical, 0.1 * (behind - wanted)), 0.25 * length);
      last_begun = s.begun;
#ifdef GOWJ_DEV_TOOLS
      static int seen = 0;
      if (static const bool each = std::getenv("GOWJ_EACH") != nullptr; each || ++seen % (std::getenv("GOWJ_STALL") ? 8 : 60) < (std::getenv("GOWJ_STALL") ? 1 : 4)) {
        const auto ms = [&](double v) { return v * 1000 / double(second); };
        REXLOG_WARN("TIMELINE length {:.1f} behind {:.1f} need {:.1f} | handed over {:.1f} finished {:.1f} after its start, waited at the door {:.1f}, count {}", ms(length), ms(behind), ms(need),
                    ms(double(s.handed - s.begun)), ms(double(now - s.begun)), ms(double(s.waited)), s.count);
      }
#endif
    }
    const auto due_at = [&](int i) { return s.count ? s.begun + int64_t(behind - length * (1.0 - double(i + 1) / n)) : now; };
    // Closer together than the screen refreshes, one of two pictures is never seen.
    const double hertz = g_hertz.load(std::memory_order_relaxed);
    const int64_t apart = int64_t(double(second) * 1.01 / (hertz > 0 ? hertz : 1000.0));
    int64_t due = now;
    for (int i = 0; i <= s.count && SUCCEEDED(hr); ++i) {
      if (!s.pictures[i]) continue;
      const bool real = i == s.count;
      // No room for this one: it would make the next one late, and late pictures show an uneven motion. A missing one does not.
      if (!real && std::max({Ticks(), last + apart, due_at(i)}) + apart * 3 / 4 > due_at(i + 1)) continue;
      due = std::max(due_at(i), last + apart);
      last = std::max(due, Ticks());
#ifdef GOWJ_DEV_TOOLS
      const int64_t begun_at = last == due ? due - second * 15 / 10000 : last;
#endif
      ID3D12Resource* shown = s.pictures[i];
#ifdef GOWJ_DEV_TOOLS
      // Test: GOWJ_WARP_PAIR=1 also keeps every made-up picture as it was before the warp.
      if (static const bool pairs = std::getenv("GOWJ_WARP_PAIR") != nullptr; pairs && s.plain && !real) {
        m.queue->Wait(m.make.done.Get(), s.made_all);
        ToBackBuffer(s.chain.Get(), MadeBegin(m.show), shown);
        MadeSend(m.show);
        DumpShot(s.chain.Get(), m.queue.Get());
      }
#endif
      if (s.plain) {
        // As late as the card needs for it: the aim is read now.
        SleepUntil(due - TicksPerSecond() * 15 / 10000);
        if (i && !real) m.turning.queue->Wait(m.make.done.Get(), s.made_all);
        m.turning.queue->Wait(m.show.done.Get(), m.show.value);  // the last picture lies in the same texture
        shown = TurnPicture(MadeBegin(m.turning), shown, s, 1.0 - double(i + 1) / double(s.count + 1), real, due);
        MadeSend(m.turning);
        m.queue->Wait(m.turning.done.Get(), m.turning.value);
      } else {
        m.queue->Wait(m.make.done.Get(), s.copied);
        if (i && !real) m.queue->Wait(m.make.done.Get(), s.made_all);
      }
      ToBackBuffer(s.chain.Get(), MadeBegin(m.show), shown);
      MadeSend(m.show);
#ifdef GOWJ_DEV_TOOLS
      const int64_t sent = Ticks();
#endif
      if (s.count) SleepUntil(due);
#ifdef GOWJ_DEV_TOOLS
      const int64_t woke = Ticks();
      if (static const bool stages = std::getenv("GOWJ_STAGES") != nullptr; stages) MadeWait(m.show, m.show, m.show.value);
      const int64_t drawn = Ticks();
      DumpShot(s.chain.Get(), m.queue.Get());
      CountReal();
      NotePace(i, s.count);
#endif
#ifdef GOWJ_DEV_TOOLS
      const int64_t dumped = Ticks();
#endif
      rex::glue::LatencyFrameGenPresent(m.queue.Get(), s.mark, !real, true);
      hr = g_present(s.chain.Get(), s.sync, s.flags);
      rex::glue::LatencyFrameGenPresent(m.queue.Get(), s.mark, !real, false);
#ifdef GOWJ_DEV_TOOLS
      {
        static double sum[6] = {}, most[6] = {};
        static int seen = 0;
        const double v[6] = {double(begun_at - due), double(sent - begun_at), double(woke - due), double(drawn - woke), double(dumped - drawn), double(Ticks() - dumped)};
        for (int k = 0; k < 6; ++k) sum[k] += v[k], most[k] = std::max(most[k], v[k]);
        if (++seen == 400) {
          std::string text;
          const char* name[6] = {"begun after due", "recording", "woke after due", "card", "dump", "present"};
          for (int k = 0; k < 6; ++k) {
            char b[96];
            std::snprintf(b, sizeof b, " %s %.2f (%.2f),", name[k], sum[k] / seen * 1000 / double(second), most[k] * 1000 / double(second));
            text += b, sum[k] = 0, most[k] = -1e18;
          }
          seen = 0;
          REXLOG_WARN("STAGES mean (most) ms:{}", text);
        }
      }
      if (real) GowjLatencyShown(m.queue.Get());
#endif
      g_pictures.fetch_add(1, std::memory_order_relaxed);
      if (const int64_t at = Ticks(); s.count) {
        if (const double apart_ms = double(at - log.shown) * 1000 / double(second); apart_ms < 100) ++log.apart, log.sum += apart_ms, log.square += apart_ms * apart_ms;
        log.shown = at;
        log.shown_made += !real;
      }
    }
    if (s.count) {
      const double ms = 1000 / double(second);
      ++log.frames;
      log.made += s.count;
      log.late += now > due_at(0);
      log.behind += behind * ms;
      log.most_behind = std::max(log.most_behind, behind * ms);
      if (now - log.since > second * 10) {
        DXGI_FRAME_STATISTICS screen{};
        const HRESULT got = s.chain->GetFrameStatistics(&screen);
        const double mean = log.sum / std::max(log.apart, 1);
        if (log.since && log.frames > 1)
          REXLOG_INFO("FRAMEGEN {:.0f} Hz: {} frames with {} made-up pictures, {} of them shown, {} frames late; pictures {:.2f} ms apart +-{:.2f}, {:.1f} ms behind the game (most {:.1f}); screen: {} pictures in {} refreshes, 0x{:08X}",
                      hertz, log.frames, log.made, log.shown_made, log.late, mean, std::sqrt(std::max(0.0, log.square / std::max(log.apart, 1) - mean * mean)), log.behind / log.frames, log.most_behind,
                      screen.PresentCount - log.screen.PresentCount, screen.PresentRefreshCount - log.screen.PresentRefreshCount, uint32_t(got));
        const int64_t shown = log.shown;
        log = {};
        log.since = now, log.shown = shown, log.screen = screen;
      }
    }
    s.chain.Reset();
    {
      std::lock_guard lock(m.mu);
      --m.unfinished;
      m.last_copy = m.show.value;
      m.result = hr;
    }
    m.changed.notify_all();
  }
}

// How many made-up pictures fit between two frames without showing more than the screen can: past its refresh rate they
// collide with it, get lost or tear, and cost the game speed for nothing.
int MostPictures(IDXGISwapChain* sc) {
  double hertz = g_hertz.load(std::memory_order_relaxed);
  static uint32_t tick = 0;
  static int most = 3;
  if (tick++ % 256 == 0) {
    DXGI_SWAP_CHAIN_DESC d{};
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    DEVMODEW mode{};
    mode.dmSize = sizeof mode;
    hertz = 0;
    if (SUCCEEDED(sc->GetDesc(&d)) && GetMonitorInfoW(MonitorFromWindow(d.OutputWindow, MONITOR_DEFAULTTONEAREST), &info) &&
        EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
      hertz = mode.dmDisplayFrequency;
#ifdef GOWJ_DEV_TOOLS
    if (const char* e = std::getenv("GOWJ_REFRESH")) hertz = std::atof(e);
#endif
    g_hertz.store(hertz, std::memory_order_relaxed);
  }
  const double refreshes = hertz * double(g_frame_ticks.load(std::memory_order_relaxed)) / double(TicksPerSecond());
  if (refreshes <= 0) return 3;
  // A few too many are fine: the showing thread leaves out those that do not fit.
  while (most > 1 && refreshes * 1.1 < most + 1) --most;
  while (most < 3 && refreshes * 1.05 >= most + 2) ++most;
  return most;
}

#ifdef GOWJ_DEV_TOOLS
// Test: when the card is through with the frame, its copy, the first and the last made-up picture, all after its start.
struct Stage { int64_t begun, handed; UINT64 painted, copied, made, all; };
void NoteStages(const Stage& s) {
  static std::mutex mu;
  static std::condition_variable changed;
  static std::deque<Stage> waiting;
  static const bool started = [] {
    std::thread([] {
      HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      double sum[5] = {};
      int n = 0;
      for (;;) {
        Stage t;
        {
          std::unique_lock lock(mu);
          changed.wait(lock, [] { return !waiting.empty(); });
          t = waiting.front();
          waiting.pop_front();
        }
        double at[5] = {double(t.handed)};
        const std::pair<ID3D12Fence*, UINT64> f[4] = {{g_made.painted.Get(), t.painted}, {g_made.make.done.Get(), t.copied}, {g_made.make.done.Get(), t.made}, {g_made.make.done.Get(), t.all}};
        for (int i = 0; i < 4; ++i) {
          if (f[i].first->GetCompletedValue() < f[i].second) f[i].first->SetEventOnCompletion(f[i].second, e), WaitForSingleObject(e, 1000);
          at[i + 1] = double(Ticks());
        }
        const double ms = 1000 / double(TicksPerSecond());
        if ((at[4] - double(t.begun)) * ms > 300) continue;
        for (int i = 0; i < 5; ++i) sum[i] += (at[i] - double(t.begun)) * ms;
        if (++n < 300) continue;
        REXLOG_WARN("PIPE ms after the start: handed over {:.1f}, painted {:.1f}, copied {:.1f}, first made {:.1f}, all made {:.1f}", sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, sum[4] / n);
        n = 0;
        for (double& x : sum) x = 0;
      }
    }).detach();
    return true;
  }();
  (void)started;
  {
    std::lock_guard lock(mu);
    waiting.push_back(s);
  }
  changed.notify_one();
}
#endif
HRESULT PresentMadeUp(IDXGISwapChain* sc, UINT sync, UINT flags) {
  static const auto begin = PluginFunction<int (*)(uint64_t*)>("gowj_framegen_begin");
  static const auto evaluate = PluginFunction<bool (*)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*, ID3D12Resource*, bool, int, int)>("gowj_framegen_make");
  static const auto end = PluginFunction<void (*)()>("gowj_framegen_end");
  static const auto turns = PluginFunction<int (*)()>("gowj_framegen_turns");
  Made& m = g_made;
  Show s;
  if (!g.queue || !MadeReady() || m.stand_ins.empty() || FAILED(sc->QueryInterface(IID_PPV_ARGS(&s.chain)))) return g_present(sc, sync, flags);
  // The driver would throw away pictures that are still waiting for their turn.
  s.flags = flags & ~UINT(DXGI_PRESENT_RESTART);
  s.sync = sync;
  // Here and not where the picture is shown: the limiter would take the wait for its turn for a full queue and hold the
  // game back by it, which makes the next wait longer, and so on.
  rex::glue::LatencyPresent(g.device.Get(), true);
  s.mark = rex::glue::LatencyShownFrame();
  rex::glue::LatencyFrameGenHandedOver();
  if (static bool told = false; !told) {
    told = true;
    rex::glue::LatencyFrameGenQueues(m.make.queue.Get(), m.turning.queue.Get(), m.queue.Get());
  }
  ID3D12Resource* picture = m.stand_ins[m.current].Get();
  UINT64& read = m.stand_in_read[m.current % 8];
  m.current = (m.current + 1) % UINT(m.stand_ins.size());
  g.queue->Signal(m.painted.Get(), ++m.painted_value);
  m.make.queue->Wait(m.painted.Get(), m.painted_value);
  // One being shown and two behind it. With only one behind it the game waited here before its next pictures could be made, and
  // four of five frames came too late for them.
  s.handed = Ticks();
  {
    std::unique_lock lock(m.mu);
    m.changed.wait_for(lock, std::chrono::milliseconds(500), [&] { return m.unfinished < Made::kSets; });
  }
  s.waited = Ticks() - s.handed;
  m.set = (m.set + 1) % Made::kSets;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  s.chain->GetDesc1(&desc);
  if (!MadeTex(m.finished[m.set], desc.Width, desc.Height, desc.Format, false)) return g_present(sc, sync, flags);
  ID3D12Resource* finished = m.finished[m.set].res.Get();
  {
    auto* list = MadeBegin(m.make);
    D3D12_RESOURCE_BARRIER b[2] = {Transition(picture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                   Transition(finished, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
    list->ResourceBarrier(2, b);
    list->CopyResource(finished, picture);
    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    list->ResourceBarrier(2, b);
    MadeSend(m.make);
  }
  s.copied = m.make.value;
  int count = std::min(begin ? begin(&s.id) : 0, MostPictures(sc));
  if (count > 0) {
    bool ok = true;
    for (int i = 0; i < count; ++i) ok = ok && MadeTex(m.made[m.set][i], desc.Width, desc.Height, desc.Format, true);
    ID3D12Resource* plain = g_plain;
    // Turned pictures get the HUD of the finished frame laid over them, so the made-up ones are made without it.
    const int how = plain && turns ? turns() : 0;
    if (how && MadeTex(m.composed, desc.Width, desc.Height, desc.Format, true) && MadeTex(m.clean[m.set], desc.Width, desc.Height, plain->GetDesc().Format, false)) {
      s.plain = m.clean[m.set].res.Get();
      s.turn = how & 2;
    }
    {
      static const auto camera = PluginFunction<bool (*)(uint64_t, float*)>("gowj_framegen_camera");
      float vp[16];
      s.frame = m.latency_frame[s.id % 8].load();
      if (camera && camera(s.id, vp)) s.frame = rex::glue::AimFrame(s.frame, vp);
      s.begun = int64_t(double(rex::glue::LatencyFrameUs(s.frame)) * 1e-6 * double(TicksPerSecond()));
    }
    const auto make = [&](ID3D12GraphicsCommandList* list, int index) {
      ID3D12Resource* out = m.made[m.set][index - 1].res.Get();
      D3D12_RESOURCE_BARRIER b[3] = {Transition(out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                     Transition(picture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
      if (plain) b[2] = Transition(plain, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      const UINT n = plain ? 3 : 2;
      list->ResourceBarrier(n, b);
      const bool made = evaluate(list, s.plain ? plain : picture, s.plain ? nullptr : plain, out, HdrIsOn(), index, count);
      for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
      list->ResourceBarrier(n, b);
      if (made) s.pictures[index - 1] = out;
      return made;
    };
    if (ok) {
      auto* list = MadeBegin(m.make);
      if (s.plain) {  // the game draws the next frame over its own while this one is still being shown
        D3D12_RESOURCE_BARRIER b[2] = {Transition(plain, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       Transition(s.plain, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
        list->ResourceBarrier(2, b);
        list->CopyResource(s.plain, plain);
        for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        list->ResourceBarrier(2, b);
      }
      ok = make(list, 1);
      MadeSend(m.make);
      s.made = m.make.value;
    }
    if (ok && count > 1) {
      auto* list = MadeBegin(m.make);
      for (int i = 2; i <= count; ++i) make(list, i);
      MadeSend(m.make);
    }
    s.made_all = m.make.value;
    end();
    if (!ok) {
      count = 0;
      s.plain = nullptr;
      for (auto*& p : s.pictures) p = nullptr;
    }
  }
  s.count = count;
  s.pictures[count] = finished;
#ifdef GOWJ_DEV_TOOLS
  if (count && s.begun) NoteStages({s.begun, s.handed, m.painted_value, s.copied, s.made, s.made_all});
#endif
  read = m.make.value;
  HRESULT hr;
  {
    std::lock_guard lock(m.mu);
    m.waiting.push_back(std::move(s));
    ++m.unfinished;
    hr = m.result;
  }
  m.changed.notify_all();
  g.queue->Wait(m.make.done.Get(), m.stand_in_read[m.current % 8]);  // before the game draws over the oldest stand-in
  rex::glue::LatencyPresent(nullptr, false);
  return hr;
}

using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
ResizeFn g_resize = nullptr;
HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT format, UINT flags) {
  if (MakingUp() && g_made.show.list) {  // the queue still holds the old back buffers
    MadeIdle();
    g_made.stand_ins.clear();
  }
  return g_resize(sc, n, w, h, format, flags);
}

HRESULT OurPresent(IDXGISwapChain* sc, UINT sync, UINT flags, PresentFn present) {
  if (flags & DXGI_PRESENT_TEST) return present(sc, sync, flags);
  Apply(sc);
  PhotoAndOverlay(sc);
  ToHdr(sc);
#ifdef GOWJ_DEV_TOOLS
  InjectInput(sc);
  if (!MakingUp()) DumpShot(sc);
#endif
  if (MakingUp()) return PresentMadeUp(sc, sync, flags);
  rex::glue::LatencyPresent(g.device.Get(), true);
  const HRESULT hr = present(sc, sync, flags);
#ifdef GOWJ_DEV_TOOLS
  GowjLatencyShown(g.queue.Get());
#endif
  rex::glue::LatencyPresent(nullptr, false);
  return hr;
}

HRESULT STDMETHODCALLTYPE HookPresentChain(IDXGISwapChain* sc, UINT sync, UINT flags) {
  NoteHookEntered("Present");
  return OurPresent(sc, sync, flags, g_present);
}

HRESULT STDMETHODCALLTYPE HookPresent1Chain(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                            const DXGI_PRESENT_PARAMETERS* params) {
  NoteHookEntered("Present1");
  if (!(flags & DXGI_PRESENT_TEST)) {
    Apply(sc);
    PhotoAndOverlay(sc);
  ToHdr(sc);
  }
#ifdef GOWJ_DEV_TOOLS
  if (!(flags & DXGI_PRESENT_TEST)) {
    InjectInput(sc);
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
void PatchSwapChainObject(IUnknown* obj, IUnknown* dev, const char* how) {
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
  void** vtable = *reinterpret_cast<void***>(sc.Get());
  const bool a = PatchSlot(vtable, 8, reinterpret_cast<void*>(&HookPresentChain),
                           reinterpret_cast<void**>(&g_present));
  const bool b = PatchSlot(vtable, 22, reinterpret_cast<void*>(&HookPresent1Chain),
                           reinterpret_cast<void**>(&g_present1));
  if (MakingUp()) {
    ComPtr<IDXGISwapChain3> sc3;
    if (SUCCEEDED(sc.As(&sc3))) {
      void** v = *reinterpret_cast<void***>(sc3.Get());
      PatchSlot(v, 9, reinterpret_cast<void*>(&HookGetBuffer), reinterpret_cast<void**>(&g_get_buffer));
      PatchSlot(v, 13, reinterpret_cast<void*>(&HookResize), reinterpret_cast<void**>(&g_resize));
      PatchSlot(v, 36, reinterpret_cast<void*>(&HookCurrent), reinterpret_cast<void**>(&g_current));
    }
  }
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
  HRESULT hr = E_FAIL;
  if (dev && d && out && !g_probing.load()) {
    // Frame generation shows its pictures on a queue of its own.
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Device> device;
    const auto start = PluginFunction<int (*)(ID3D12Device*)>("gowj_framegen_start");
    const auto stop = PluginFunction<void (*)()>("gowj_framegen_stop");
    if (start && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&queue))) && SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device)))) {
      if (const int most = start(device.Get())) {
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_HIGH};
        hr = device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_made.queue));
        if (SUCCEEDED(hr)) hr = g_create_hwnd(f, g_made.queue.Get(), w, d, fs, o, out);
        if (SUCCEEDED(hr)) g_making.store(most);
        else stop();
      }
    }
  }
  if (FAILED(hr)) hr = g_create_hwnd(f, dev, w, d, fs, o, out);
  if (SUCCEEDED(hr) && out) PatchSwapChainObject(*out, dev, "CreateSwapChainForHwnd");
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

// Pictures shown since the start with frame generation, 0 without it.
extern "C" uint32_t GowjPicturesShown() { return MakingUp() ? g_pictures.load(std::memory_order_relaxed) : 0; }

// The graphics thread has finished a picture and sent off its commands.
extern "C" void GowjFrameGenReady() {
  if (!MakingUp()) return;
  static int64_t last = 0;
  const int64_t now = Ticks(), took = now - last;
  last = now;
  const int64_t smooth = g_frame_ticks.load();
  if (took < TicksPerSecond() / 5) g_frame_ticks.store(smooth ? smooth + (took - smooth) / 8 : took);
  static const auto ready = PluginFunction<uint64_t (*)()>("gowj_framegen_ready");
  if (ready) g_made.latency_frame[ready() % 8].store(rex::glue::LatencyNextFinished());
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
