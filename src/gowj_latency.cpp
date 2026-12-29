// Low latency.
//
// A frame of the game passes three threads (game, render, graphics) and the graphics card before it is shown.
// Finished work waits in line in front of the slowest of them, and every frame in that line was made from input
// that is already old. All three vendors cure it the same way: hold the game back right before it reads the
// controller, for as long as its frame would have waited anyway.
//
//   NVIDIA  Reflex through nvapi64.dll (part of the driver)
//   AMD     Anti-Lag 2 through amdxc64.dll (part of the driver, already loaded by Direct3D)
//   Intel   XeLL through libxell.dll next to the game
//
// The frame limit matters most and works on every card. Held at the end of the line, as the limiter in gowj_perf_watch.cpp does it, two
// more frames wait behind the one that is held. Held before the input there is no line at all.

#include "gowj_latency.h"

#include "gowj_aim.h"

#include "gowj_platform.h"

#ifdef _WIN32

#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

#include "../third_party/antilag2/ffx_antilag2_dx12.h"

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(gowj_low_latency, "on", "perf",
                      "Low latency: off, on, boost (also keeps the graphics card's clock up where the driver can). Holds "
                      "the game back before it reads the controller, with Reflex, Anti-Lag 2 or XeLL.");
#ifdef GOWJ_DEV_TOOLS
REXCVAR_DEFINE_BOOL(gowj_latency_vendor, true, "perf", "Test: also use the driver's limiter");
#endif
REXCVAR_DECLARE(int32_t, gowj_pace_hz);

namespace {

// ---- NVIDIA Reflex: the few public NVAPI declarations it needs (github.com/NVIDIA/nvapi, MIT) ----
struct NvSleepMode {
  uint32_t version;
  uint8_t low_latency, boost;
  uint32_t minimum_interval_us;
  uint8_t use_markers, use_min_queue_time;
  uint8_t reserved[30];
};
struct NvMarker {
  uint32_t version;
  uint64_t frame;
  uint32_t type;
  uint64_t reserved0;
  uint8_t reserved[56];
};
template <typename T>
constexpr uint32_t NvVersion(uint32_t v) { return uint32_t(sizeof(T)) | v << 16; }
using NvQuery = void*(__cdecl*)(uint32_t);
using NvInit = int(__cdecl*)();
using NvSetSleepMode = int(__cdecl*)(IUnknown*, NvSleepMode*);
using NvSleep = int(__cdecl*)(IUnknown*);
using NvSetMarker = int(__cdecl*)(IUnknown*, NvMarker*);
NvSetSleepMode g_nv_mode = nullptr;
NvSleep g_nv_sleep = nullptr;
NvSetMarker g_nv_marker = nullptr;

// ---- Intel XeLL (github.com/intel/xess, xell.h) ----
struct XellSleepParams {
  uint32_t minimum_interval_us;
  uint32_t low_latency : 1, boost : 1, reserved : 30;
};
using XellCreate = int(__cdecl*)(ID3D12Device*, void**);
using XellSetMode = int(__cdecl*)(void*, const XellSleepParams*);
using XellSleep = int(__cdecl*)(void*, uint32_t);
using XellMarker = int(__cdecl*)(void*, uint32_t, int);
void* g_xell = nullptr;
XellSetMode g_xell_mode = nullptr;
XellSleep g_xell_sleep = nullptr;
XellMarker g_xell_marker = nullptr;

AMD::AntiLag2DX12::Context g_amd = {};

enum Marker { kSimStart = 0, kSimEnd, kSubmitStart, kSubmitEnd, kPresentStart, kPresentEnd, kInput };
enum Backend { kNone, kReflex, kAntiLag, kXell, kPlain };

std::atomic<int> g_backend{kNone};
std::atomic<ID3D12Device*> g_device{nullptr};
std::atomic<uint32_t> g_game_thread{0};
std::atomic<uint64_t> g_looked_us{0};  // when the game last ran its look code, once in every frame
std::atomic<uint64_t> g_started{0};   // frames the game began (input read)
std::atomic<uint64_t> g_done{0};      // frames the graphics thread finished
std::atomic<int64_t> g_offset{0};     // done + offset = number of the frame that was finished
std::atomic<uint64_t> g_shown{0};     // number of the newest finished frame
std::atomic<uint64_t> g_present{0};   // the one between the two present marks
std::atomic<uint64_t> g_input_us[64]{};
std::atomic<uint32_t> g_latency_us{0};
bool g_on = false, g_boost = false;
int g_hz = -1;

uint64_t NowUs() {
  static const int64_t f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return q.QuadPart; }();
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return uint64_t(t.QuadPart / f * 1000000 + t.QuadPart % f * 1000000 / f);
}

// The frame limit: an even beat of the moments the input is read.
struct Beat {
  uint64_t due = 0;
  void Wait(int hz) {
    if (hz <= 0) { due = 0; return; }
    const uint64_t step = 1000000u / uint32_t(hz), start = NowUs();
    due = due + step > start && due < start + step ? due + step : start;
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (uint64_t now; (now = NowUs()) < due;) {
      const uint64_t left = due - now;
      LARGE_INTEGER in;
      in.QuadPart = -int64_t(left > 700 ? left - 600 : 0) * 10;
      if (in.QuadPart && timer && SetWaitableTimer(timer, &in, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(timer, 20);
      else
        YieldProcessor();
    }
  }
} g_beat;

void Mark(uint64_t frame, Marker type) {
  ID3D12Device* device = g_device.load(std::memory_order_relaxed);
  if (!device || !frame) return;
  switch (g_backend.load(std::memory_order_relaxed)) {
    case kReflex: {
      NvMarker m = {};
      m.version = NvVersion<NvMarker>(1);
      m.frame = frame;
      m.type = type;
      g_nv_marker(device, &m);
      break;
    }
    case kXell:
      g_xell_marker(g_xell, uint32_t(frame), type);
      break;
    default:
      break;
  }
}

Backend Pick(ID3D12Device* device) {
  if (HMODULE nv = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
    const auto query = reinterpret_cast<NvQuery>(GetProcAddress(nv, "nvapi_QueryInterface"));
    const auto init = query ? reinterpret_cast<NvInit>(query(0x0150e828)) : nullptr;
    if (init && init() == 0) {
      g_nv_mode = reinterpret_cast<NvSetSleepMode>(query(0xac1ca9e0));
      g_nv_sleep = reinterpret_cast<NvSleep>(query(0x852cd1d2));
      g_nv_marker = reinterpret_cast<NvSetMarker>(query(0xd9984c05));
      NvSleepMode m = {};
      m.version = NvVersion<NvSleepMode>(1);
      if (g_nv_mode && g_nv_sleep && g_nv_marker && g_nv_mode(device, &m) == 0) return kReflex;
    }
  }
  if (AMD::AntiLag2DX12::Initialize(&g_amd, device) == S_OK) return kAntiLag;
  wchar_t home[1024];
  const DWORD n = GetEnvironmentVariableW(L"GOWJ_HOME", home, 1024);
  HMODULE xe = n && n < 1024 ? LoadLibraryExW((std::wstring(home) + L"\\libxell.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) : nullptr;
  if (!xe) xe = LoadLibraryW(L"libxell.dll");
  if (xe) {
    const auto create = reinterpret_cast<XellCreate>(GetProcAddress(xe, "xellD3D12CreateContext"));
    g_xell_mode = reinterpret_cast<XellSetMode>(GetProcAddress(xe, "xellSetSleepMode"));
    g_xell_sleep = reinterpret_cast<XellSleep>(GetProcAddress(xe, "xellSleep"));
    g_xell_marker = reinterpret_cast<XellMarker>(GetProcAddress(xe, "xellAddMarkerData"));
    if (create && g_xell_mode && g_xell_sleep && g_xell_marker && create(device, &g_xell) == 0) return kXell;
  }
  return kPlain;
}

// Game thread only. Reads the settings and tells the driver when they changed.
void Configure(ID3D12Device* device, int backend) {
  const std::string& mode = REXCVAR_GET(gowj_low_latency);
  const bool on = mode != "off", boost = mode == "boost";
  const int hz = std::max(0, REXCVAR_GET(gowj_pace_hz));
  if (on == g_on && boost == g_boost && hz == g_hz) return;
  g_on = on;
  g_boost = boost;
  g_hz = hz;
  if (backend == kReflex) {
    NvSleepMode m = {};
    m.version = NvVersion<NvSleepMode>(1);
    m.low_latency = on;
    m.boost = boost;
    g_nv_mode(device, &m);
  } else if (backend == kXell) {
    XellSleepParams p = {};
    p.low_latency = on;
    p.boost = boost;
    g_xell_mode(g_xell, &p);
  }
  REXLOG_INFO("LATENCY {} {}{} limit={}", rex::glue::LatencyName(), on ? "on" : "off", boost ? " with boost" : "", hz);
}

}  // namespace

namespace rex::glue {

void LatencyNoteGameThread() {
  g_game_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
  g_looked_us.store(NowUs(), std::memory_order_relaxed);
}

bool LatencyPaces() {
  const int b = g_backend.load(std::memory_order_relaxed);
  return g_on && b != kNone && g_game_thread.load(std::memory_order_relaxed) != 0;
}

uint64_t LatencyFrame() { return g_started.load(std::memory_order_acquire); }

uint64_t LatencyNextFinished() {
  return uint64_t(std::max<int64_t>(0, int64_t(g_done.load(std::memory_order_acquire)) + 1 + g_offset.load(std::memory_order_relaxed)));
}

double LatencySinceInput(uint64_t frame) {
  const uint64_t t = g_input_us[frame % 64].load(std::memory_order_relaxed);
  return t ? double(NowUs() - t) * 1e-6 : 0.0;
}

const char* LatencyName() {
  switch (g_backend.load(std::memory_order_relaxed)) {
    case kReflex: return "Reflex";
    case kAntiLag: return "Anti-Lag 2";
    case kXell: return "XeLL";
    case kPlain: return "On";
    default: return "";
  }
}

double LatencyMs() { return g_latency_us.load(std::memory_order_relaxed) / 1000.0; }

void LatencyBeforeInput(uint32_t user) {
  if (user != 0 || GetCurrentThreadId() != g_game_thread.load(std::memory_order_relaxed)) return;
  ID3D12Device* device = g_device.load(std::memory_order_acquire);
  if (!device) return;
  // The game reads the controller more than once in a frame. The first time after its look code ran begins a new
  // one; where nobody looks around (menus, movies) a finished picture tells.
  static uint64_t last_done = 0, last_us = 0;
  const uint64_t done = g_done.load(std::memory_order_acquire), now = NowUs(), looked = g_looked_us.load(std::memory_order_relaxed);
  if (now - looked < 200000 ? looked <= last_us : done == last_done && now - last_us < 50000) return;
  last_done = done;

  const int backend = g_backend.load(std::memory_order_relaxed);
  Configure(device, backend);
  const uint64_t previous = g_started.load(std::memory_order_relaxed);
  Mark(previous, kSimEnd);
  const uint64_t frame = previous + 1;

  if (g_on) {
    g_beat.Wait(g_hz);
    switch (backend) {
      case kReflex:
        g_nv_sleep(device);
        break;
      case kAntiLag:
        AMD::AntiLag2DX12::Update(&g_amd, true, 0);
        break;
      case kXell:
        g_xell_sleep(g_xell, uint32_t(frame));
        break;
      default:
        break;
    }
  } else if (backend == kAntiLag && g_amd.m_enabled) {
    AMD::AntiLag2DX12::Update(&g_amd, false, 0);
  }
  // Both counts began at different times. Held for a good part of a frame, the line behind this one has run empty
  // by now; running freely, two frames are still on their way at best (measured: a turn of the stick shows in the
  // third picture). So the smallest distance seen lately tells which of the game's frames was finished last.
  static int64_t least = INT64_MAX, least_next = INT64_MAX;
  static uint32_t counted = 0;
  static double held = 0, interval = 0;
  const uint64_t after = NowUs();
  held += (double(after - now) - held) * 0.05;
  interval += (std::min(double(after - last_us), 100000.0) - interval) * 0.05;
  const int64_t waiting = held > interval * 0.25 ? 0 : 2;
  const int64_t distance = int64_t(previous) - int64_t(g_done.load(std::memory_order_acquire)) - waiting;
  least_next = std::min(least_next, distance);
  if (++counted % 128 == 0) {
    least = least_next;
    least_next = INT64_MAX;
  }
  g_offset.store(std::min(least, least_next), std::memory_order_relaxed);
  last_us = after;
  g_input_us[frame % 64].store(last_us, std::memory_order_relaxed);
  g_started.store(frame, std::memory_order_release);
  Mark(frame, kSimStart);
  Mark(frame, kInput);
}

void LatencyFrameDone() {
  const uint64_t frame = uint64_t(std::max<int64_t>(1, int64_t(g_done.fetch_add(1, std::memory_order_acq_rel)) + 1 + g_offset.load(std::memory_order_relaxed)));
  g_shown.store(frame, std::memory_order_release);
  {
    using Camera = uint32_t (*)(float*);
    static Camera camera = nullptr;
    if (!camera) {
      AimConnect();
      if (HMODULE m = GetModuleHandleA("rexgpu-xenos.dll")) camera = reinterpret_cast<Camera>(GetProcAddress(m, "gowj_finished_camera"));
    }
    float c[20];
    if (camera && camera(c)) AimCamera(frame, c);
  }
  Mark(frame, kSubmitEnd);
  Mark(frame + 1, kSubmitStart);  // the graphics thread goes straight on with the next one
}

void LatencyPresent(ID3D12Device* device, bool start) {
  if (!start) {
    Mark(g_present.load(std::memory_order_relaxed), kPresentEnd);
    return;
  }
  if (!g_device.load(std::memory_order_relaxed)) {
    if (!device) return;
    Backend b = Pick(device);
#ifdef GOWJ_DEV_TOOLS
    if (!REXCVAR_GET(gowj_latency_vendor)) b = kPlain;
#endif
    g_backend.store(b, std::memory_order_relaxed);
    device->AddRef();
    g_device.store(device, std::memory_order_release);
    REXLOG_INFO("LATENCY using {}", b == kPlain ? "the plain frame limit" : LatencyName());
  }
  const uint64_t frame = g_shown.load(std::memory_order_acquire);
  // The overlay repaints pictures that were shown already.
  if (frame == g_present.exchange(frame, std::memory_order_relaxed)) {
    g_present.store(0, std::memory_order_relaxed);
    return;
  }
  Mark(frame, kPresentStart);
  const uint64_t input = g_input_us[frame % 64].load(std::memory_order_relaxed), now = NowUs();
  if (input && now > input && now - input < 500000) {
    const double old = g_latency_us.load(std::memory_order_relaxed);
    g_latency_us.store(uint32_t(old + (double(now - input) - old) * 0.05), std::memory_order_relaxed);
  }
}

}  // namespace rex::glue

#ifdef GOWJ_DEV_TOOLS
// Test: what the NVIDIA driver itself says about the last 64 frames, in milliseconds.
static void ReportDriver() {
  struct Frame {
    uint64_t id, input, sim_start, sim_end, submit_start, submit_end, present_start, present_end, driver_start, driver_end, queue_start, queue_end, gpu_start, gpu_end;
    uint32_t active_us, frame_us;
    uint64_t camera;
    uint32_t copy_us, ai_us;
    uint8_t reserved[104];
  };
  struct Report {
    uint32_t version;
    Frame frame[64];
    uint8_t reserved[32];
  };
  static Report rep;
  const auto query = reinterpret_cast<NvQuery>(GetProcAddress(GetModuleHandleW(L"nvapi64.dll"), "nvapi_QueryInterface"));
  const auto get = reinterpret_cast<int(__cdecl*)(IUnknown*, Report*)>(query(0x1a587f9c));
  rep = {};
  rep.version = NvVersion<Report>(1);
  const int hr = get(g_device.load(), &rep);
  double present = 0, gpu = 0, queue = 0, frame = 0;
  int n = 0;
  for (const Frame& f : rep.frame) {
    if (!f.id || f.gpu_end <= f.input || f.present_start <= f.input) continue;
    present += double(f.present_start - f.input);
    gpu += double(f.gpu_end - f.input);
    queue += double(f.gpu_start) - double(f.submit_end);
    frame += f.frame_us;
    ++n;
  }
  if (!n) { REXLOG_WARN("LATENCY driver report: result {}, no frames", hr); return; }
  REXLOG_WARN("LATENCY driver: input to present {:.2f}, to finished picture {:.2f}, waiting for the card {:.2f}, frame {:.2f} ({} frames), own count {:.2f}",
              present / n / 1000, gpu / n / 1000, queue / n / 1000, frame / n / 1000, n, rex::glue::LatencyMs());
}
// Test: the time from a step of the right stick, as the game reads it, to the present of the first picture whose
// camera turned. Independent of the frame numbers above.
static std::atomic<uint64_t> g_gowj_stick_us{0};
extern "C" void GowjLatencyStick(int x) {
  static int last = 0;
  if ((std::abs(x) > 8000) != (std::abs(last) > 8000) && std::abs(x) > 8000) g_gowj_stick_us.store(NowUs());
  last = x;
}

// Graphics thread, once per finished frame.
static std::atomic<bool> g_turned{false};
extern "C" void GowjLatencyCamera() {
  using Camera = uint32_t (*)(float*);
  static Camera camera = nullptr;
  static float last[20] = {};
  if (!camera) {
    if (HMODULE m = GetModuleHandleA("rexgpu-xenos.dll")) camera = reinterpret_cast<Camera>(GetProcAddress(m, "gowj_finished_camera"));
    if (!camera) return;
  }
  float now[20];
  if (!camera(now)) return;
  float turned = 0;
  for (int i : {3, 7, 11}) turned += std::abs(now[i] - last[i]);
  std::memcpy(last, now, sizeof last);
  const uint64_t t = g_gowj_stick_us.load();
  if (t) REXLOG_INFO("LATENCY camera turned by {:.5f} after {:.2f} ms", turned, double(NowUs() - t) / 1000.0);
  if (turned > 1e-3f && t) g_turned.store(true);
}

// Right after the present: waits for the graphics card, which disturbs nothing before the measured picture.
extern "C" void GowjLatencyShown(ID3D12CommandQueue* queue) {
  static double sum = 0, sum_gpu = 0;
  static int count = 0;
  static ID3D12Fence* fence = nullptr;
  static HANDLE event = nullptr;
  static uint32_t frames = 0;
  if (++frames % 400 == 0) {
    REXLOG_WARN("LATENCY own count {:.2f} ms", rex::glue::LatencyMs());
    if (g_backend.load() == kReflex) ReportDriver();
  }
  if (!g_turned.exchange(false) || !queue) return;
  const uint64_t t = g_gowj_stick_us.exchange(0);
  if (!t) return;
  const double ms = double(NowUs() - t) / 1000.0;
  if (!fence) {
    g_device.load()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  }
  queue->Signal(fence, uint64_t(++count));
  fence->SetEventOnCompletion(uint64_t(count), event);
  WaitForSingleObject(event, 200);
  const double gpu = double(NowUs() - t) / 1000.0;
  sum += ms;
  sum_gpu += gpu;
  REXLOG_WARN("LATENCY stick to turned picture {:.2f} ms, finished {:.2f} ms, means {:.2f} {:.2f} of {}, counted by frame numbers {:.2f}", ms, gpu,
              sum / count, sum_gpu / count, count, rex::glue::LatencyMs());
}
#endif

#else

namespace rex::glue {
void LatencyNoteGameThread() {}
void LatencyBeforeInput(uint32_t) {}
void LatencyFrameDone() {}
void LatencyPresent(ID3D12Device*, bool) {}
bool LatencyPaces() { return false; }
const char* LatencyName() { return ""; }
double LatencyMs() { return 0; }
uint64_t LatencyFrame() { return 0; }
uint64_t LatencyNextFinished() { return 0; }
double LatencySinceInput(uint64_t) { return 0; }
}  // namespace rex::glue

#endif
