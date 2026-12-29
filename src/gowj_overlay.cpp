// gowj - ReXGlue Recompiled Project
//
// Performance overlay (F12) and in-game menu (Insert).
//
// Drawn with ImGui into the back buffer after the final-image pipeline (gowj_fsr.cpp), right before
// Present. So SMAA and FSR stay on behind the menu and a change shows at once. The library is compiled
// into the game: the runtime has a copy of its own, with one current context for all threads, which this
// must not touch.
//
// The menu holds the settings that work without a restart. It writes them to config/gowj.toml, where the
// launcher finds them.

#include "gowj_overlay.h"
#include "gowj_photo.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

#include "../third_party/imgui/imgui.h"
#include "../third_party/imgui/imgui_impl_dx12.h"
#include "gowj_frame_stats.h"
#include "gowj_quality.h"

REXCVAR_DEFINE_BOOL(gowj_show_fps, false, "gfx",
                    "Show the performance overlay when the game starts. F12 changes it in the game.");

using Microsoft::WRL::ComPtr;
using rex::ui::VirtualKey;

extern "C" uint32_t GowjPicturesShown();  // gowj_fsr.cpp

namespace {

constexpr UINT kFrames = 3;
constexpr UINT kDescriptors = 32;
constexpr double kDefaultSensitivity = 0.003;

enum class Performance { kHidden, kCompact, kExpanded };

struct Renderer {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12DescriptorHeap> srv, rtv;
  UINT srv_size = 0;
  bool srv_used[kDescriptors] = {};
  ComPtr<ID3D12CommandAllocator> alloc[kFrames];
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  HANDLE event = nullptr;
  UINT64 value = 0, frame_value[kFrames] = {};
  UINT frame = 0, height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  bool ready = false, failed = false;
};

std::mutex g_mu;  // everything below; input comes from the window thread, drawing from the present thread
Renderer r;
FrameStats g_stats;
Performance g_performance = Performance::kHidden;
bool g_performance_set = false;
std::atomic<bool> g_menu{false};
std::string g_notice;
double g_notice_until = 0;
UINT g_client_w = 0, g_client_h = 0, g_back_w = 0, g_back_h = 0;
std::filesystem::path g_config;
std::string g_saved_limit = "60";

double NowMs() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Notice(std::string text) {
  g_notice = std::move(text);
  g_notice_until = NowMs() + 2500;
}

#include "gowj_overlay_ui.h"

// ---- D3D12 ----

void WaitIdle() {
  if (r.fence && r.fence->GetCompletedValue() < r.value) {
    r.fence->SetEventOnCompletion(r.value, r.event);
    WaitForSingleObject(r.event, 2000);
  }
}

void Stop() {
  WaitIdle();
  if (r.ready) ImGui_ImplDX12_Shutdown();
  if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
  if (r.event) CloseHandle(r.event);
  r = Renderer{};
}

void AllocSrv(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
  UINT i = 0;
  while (i + 1 < kDescriptors && r.srv_used[i]) ++i;
  r.srv_used[i] = true;
  *cpu = r.srv->GetCPUDescriptorHandleForHeapStart();
  *gpu = r.srv->GetGPUDescriptorHandleForHeapStart();
  cpu->ptr += SIZE_T(i) * r.srv_size;
  gpu->ptr += UINT64(i) * r.srv_size;
}

void FreeSrv(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
  r.srv_used[(cpu.ptr - r.srv->GetCPUDescriptorHandleForHeapStart().ptr) / r.srv_size] = false;
}

bool Start(ID3D12CommandQueue* queue, const DXGI_SWAP_CHAIN_DESC1& desc) {
  r.queue = queue;
  r.format = desc.Format;
  r.height = desc.Height;
  if (FAILED(queue->GetDevice(IID_PPV_ARGS(&r.device)))) return false;
  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kDescriptors, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.srv)))) return false;
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  if (FAILED(r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.rtv)))) return false;
  r.srv_size = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  for (auto& a : r.alloc) {
    if (FAILED(r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
  }
  if (FAILED(r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.alloc[0].Get(), nullptr, IID_PPV_ARGS(&r.list))) ||
      FAILED(r.list->Close()) || FAILED(r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r.fence)))) {
    return false;
  }
  r.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
  const float scale = 1.5f * std::clamp(float(desc.Height) / 1080, 0.67f, 2.0f);
  char windows[MAX_PATH] = {};
  GetWindowsDirectoryA(windows, MAX_PATH);
  const std::string font = std::string(windows) + "\\Fonts\\bahnschrift.ttf";
  if (GetFileAttributesA(font.c_str()) == INVALID_FILE_ATTRIBUTES || !io.Fonts->AddFontFromFileTTF(font.c_str(), 18 * scale)) {
    ImFontConfig config;
    config.SizePixels = 18 * scale;
    io.Fonts->AddFontDefault(&config);
  }
  ApplyStyle(scale);

  ImGui_ImplDX12_InitInfo info;
  info.Device = r.device.Get();
  info.CommandQueue = queue;
  info.NumFramesInFlight = kFrames;
  info.RTVFormat = desc.Format;
  info.SrvDescriptorHeap = r.srv.Get();
  info.SrvDescriptorAllocFn = AllocSrv;
  info.SrvDescriptorFreeFn = FreeSrv;
  r.ready = ImGui_ImplDX12_Init(&info);
  return r.ready;
}

ImGuiKey ToImGui(VirtualKey key) {
  switch (key) {
    case VirtualKey::kUp: return ImGuiKey_UpArrow;
    case VirtualKey::kDown: return ImGuiKey_DownArrow;
    case VirtualKey::kLeft: return ImGuiKey_LeftArrow;
    case VirtualKey::kRight: return ImGuiKey_RightArrow;
    case VirtualKey::kReturn: return ImGuiKey_Enter;
    case VirtualKey::kSpace: return ImGuiKey_Space;
    default: return ImGuiKey_None;
  }
}

}  // namespace

namespace rex::glue {

void OverlayNoteFrame(size_t kind, uint64_t interval_us) {
  if (kind != 1 || !interval_us) return;
  std::lock_guard lock(g_mu);
  g_stats.Add(NowMs(), interval_us / 1000.0);
}

void OverlaySetConfigPath(const std::filesystem::path& path) {
  std::lock_guard lock(g_mu);
  g_config = path;
}

void OverlayNotice(const std::string& text) {
  std::lock_guard lock(g_mu);
  Notice(text);
}

bool OverlayMenuOpen() { return g_menu.load(std::memory_order_relaxed); }

bool OverlayKey(VirtualKey key, bool down) {
  const bool menu = OverlayMenuOpen();
  switch (key) {
    case VirtualKey::kInsert:
    case VirtualKey::kF12:
    case VirtualKey::kF9:  // the key of earlier versions
    case VirtualKey::kF7:
    case VirtualKey::kF8:
    case VirtualKey::kF10:
    case VirtualKey::kF5:
    case VirtualKey::kF6: break;
    case VirtualKey::kEscape:
      if (!menu) return false;
      break;
    default: {
      if (!menu) return false;
      const ImGuiKey k = ToImGui(key);
      std::lock_guard lock(g_mu);
      if (k != ImGuiKey_None && r.ready) ImGui::GetIO().AddKeyEvent(k, down);
      return down;  // a release also goes to the game, which may have seen the press
    }
  }
  if (!down) return true;
  std::lock_guard lock(g_mu);
  switch (key) {
    case VirtualKey::kInsert: g_menu = !menu; break;
    case VirtualKey::kEscape: g_menu = false; break;
    case VirtualKey::kF7: ToggleRayTracing(); break;
    case VirtualKey::kF8: ToggleLimit(); break;
    case VirtualKey::kF10:
      if (const char* why = NoRayTracing()) Notice(std::string("Ray tracing needs ") + why);
      else PhotoStart();
      break;
    case VirtualKey::kF5: StepSensitivity(-1); break;
    case VirtualKey::kF6: StepSensitivity(1); break;
    default:
      g_performance = g_performance == Performance::kHidden    ? Performance::kCompact
                      : g_performance == Performance::kCompact ? Performance::kExpanded
                                                               : Performance::kHidden;
  }
  if (!g_menu && r.ready) {  // nothing may stay pressed in the closed menu
    ImGui::GetIO().ClearInputKeys();
    ImGui::GetIO().ClearInputMouse();
  }
  return true;
}

void OverlayMouse(int x, int y) {
  std::lock_guard lock(g_mu);
  if (!r.ready || !g_client_w || !g_client_h) return;
  ImGui::GetIO().AddMousePosEvent(float(x) * g_back_w / g_client_w, float(y) * g_back_h / g_client_h);
}

void OverlayMouseButton(int button, bool down) {
  std::lock_guard lock(g_mu);
  if (r.ready) ImGui::GetIO().AddMouseButtonEvent(button, down);
}

void OverlayMouseWheel(float detents) {
  std::lock_guard lock(g_mu);
  if (r.ready) ImGui::GetIO().AddMouseWheelEvent(0, detents);
}

void OverlayRender(IDXGISwapChain3* chain, ID3D12CommandQueue* queue) {
  std::lock_guard lock(g_mu);
  if (!g_performance_set) {
    g_performance_set = true;
    if (REXCVAR_GET(gowj_show_fps)) g_performance = Performance::kCompact;
  }
  const bool notice = NowMs() < g_notice_until;
  if (r.failed || !queue || (g_performance == Performance::kHidden && !g_menu && !notice)) return;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (FAILED(chain->GetDesc1(&desc))) return;
  if (r.ready && (r.queue.Get() != queue || r.format != desc.Format || r.height != desc.Height)) Stop();
  if (!r.ready && !Start(queue, desc)) {
    REXLOG_WARN("performance overlay and menu unavailable");
    Stop();
    r.failed = true;
    g_menu = false;
    return;
  }
  ComPtr<ID3D12Resource> back;
  if (FAILED(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)))) return;
  g_back_w = desc.Width;
  g_back_h = desc.Height;
  HWND window = nullptr;
  RECT client{};
  if (SUCCEEDED(chain->GetHwnd(&window)) && GetClientRect(window, &client)) {
    g_client_w = UINT(client.right);
    g_client_h = UINT(client.bottom);
  }

  const UINT f = r.frame;
  r.frame = (f + 1) % kFrames;
  if (r.fence->GetCompletedValue() < r.frame_value[f]) {
    r.fence->SetEventOnCompletion(r.frame_value[f], r.event);
    WaitForSingleObject(r.event, 1000);
  }

  ImGuiIO& io = ImGui::GetIO();
  static double last = 0;
  const double now = NowMs();
  io.DisplaySize = ImVec2(float(desc.Width), float(desc.Height));
  io.DeltaTime = float(std::clamp((now - last) / 1000, 0.0001, 0.1));
  last = now;
  ImGui_ImplDX12_NewFrame();
  ImGui::NewFrame();
  float top = ImGui::GetFontSize() / 2;
  if (g_performance != Performance::kHidden) top = DrawPerformance();
  if (notice) top = DrawNotice(top);
  if (g_menu) DrawMenu(top);
  ImGui::Render();

  r.alloc[f]->Reset();
  r.list->Reset(r.alloc[f].Get(), nullptr);
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {back.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
  r.list->ResourceBarrier(1, &b);
  const auto rtv = r.rtv->GetCPUDescriptorHandleForHeapStart();
  r.device->CreateRenderTargetView(back.Get(), nullptr, rtv);
  r.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  ID3D12DescriptorHeap* heaps[] = {r.srv.Get()};
  r.list->SetDescriptorHeaps(1, heaps);
  ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), r.list.Get());
  std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
  r.list->ResourceBarrier(1, &b);
  if (FAILED(r.list->Close())) return;
  ID3D12CommandList* lists[] = {r.list.Get()};
  queue->ExecuteCommandLists(1, lists);
  queue->Signal(r.fence.Get(), ++r.value);
  r.frame_value[f] = r.value;
}

}  // namespace rex::glue
