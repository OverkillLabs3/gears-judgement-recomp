// gowj - ReXGlue Recompiled Project
//
// Picks graphics settings from what the machine can do.
//
// Rationale: 2x internal resolution (2560x1440) with the ROV render-target path holds 60 fps
// on an RTX 5070 Ti, but the same setting ran at about 20 fps on an RTX 2070 SUPER, so neither
// monitor height nor video memory alone predicts speed. The tier choice is therefore
// conservative, and the tuner below steps DOWN when 60 fps is not held.
//
// Every maker's cards get the same renderer and the same tiers. The native renderer needs nothing beyond
// Direct3D 12 feature level 11_0. Only the older "standard" renderer differs: it models the video memory in the
// pixel shader (ROV) on NVIDIA and uses the runtime's choice elsewhere, where High is not picked automatically.

#include "gowj_quality.h"

#include "gowj_platform.h"
#ifdef _WIN32
#include <d3d12.h>
#include <dxgi1_4.h>
#elif defined(__linux__)
#include <dlfcn.h>
#include <vulkan/vulkan_core.h>
#endif

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_BOOL(gowj_low_end_tweaks, true, "gfx",
                    "Low level only: switch off the game's lights, shadows, decals and post effects "
                    "(applied to a cached copy of the game's own config; Medium and High never use it)");
REXCVAR_DEFINE_STRING(gowj_renderer, "auto", "gfx",
                      "How the console's video memory is modelled: auto or native (render targets are ordinary "
                      "textures, the fastest on every graphics card), or standard (the older way, closer to the "
                      "console: use it when lighting or effects look wrong). Restart needed.");

REXCVAR_DEFINE_STRING(gowj_quality, "auto", "gfx",
                      "Graphics quality tier: auto (probe the GPU, step down if 60 fps is not "
                      "held), low (handheld / integrated), medium, high.");

namespace rex::glue {
namespace {

std::string Narrow(const wchar_t* w) {
  std::string s;
  for (; *w; ++w) s += char(*w < 128 ? *w : '?');
  return s;
}

// Value of the active `key = value` line of a config file ("" if there is none).
std::string ConfigValue(const std::filesystem::path& path, const char* key) {
  static const char* const kBlank = " \t\r";
  static const char* const kBlankQuote = " \t\r\"";
  std::ifstream in(path);
  std::string line;
  const size_t klen = std::strlen(key);
  while (std::getline(in, line)) {
    const size_t b = line.find_first_not_of(kBlank);
    if (b == std::string::npos || line[b] == '#' || line.compare(b, klen, key) != 0) continue;
    size_t e = b + klen;
    while (e < line.size() && (line[e] == ' ' || line[e] == '\t')) ++e;
    if (e >= line.size() || line[e] != '=') continue;
    std::string v = line.substr(e + 1);
    const size_t hash = v.find('#');
    if (hash != std::string::npos) v.resize(hash);
    const size_t f = v.find_first_not_of(kBlankQuote);
    const size_t l = v.find_last_not_of(kBlankQuote);
    return f == std::string::npos ? "" : v.substr(f, l - f + 1);
  }
  return "";
}

std::string Lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

struct Probe {
  std::string name;
  uint32_t vendor = 0;
  uint64_t vram_mb = 0, budget_mb = 0;
  bool uma = false, rov = false, ok = false;
};

Probe ProbeAdapter(int wanted_index) {
  Probe p;
#ifdef _WIN32
  HMODULE dxgi = LoadLibraryA("dxgi.dll");
  HMODULE d3d12 = LoadLibraryA("d3d12.dll");
  if (!dxgi || !d3d12) return p;
  auto create_factory = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(
      GetProcAddress(dxgi, "CreateDXGIFactory1"));
  auto create_device = reinterpret_cast<HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID,
                                                         void**)>(
      GetProcAddress(d3d12, "D3D12CreateDevice"));
  IDXGIFactory1* factory = nullptr;
  if (!create_factory || !create_device ||
      FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
    return p;
  }
  IDXGIAdapter1* chosen = nullptr;
  SIZE_T best_vram = 0;
  IDXGIAdapter1* a = nullptr;
  for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
    DXGI_ADAPTER_DESC1 d{};
    const bool usable = SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
    const bool take = usable && (wanted_index >= 0 ? int(i) == wanted_index
                                                   : d.DedicatedVideoMemory >= best_vram);
    if (take) {
      if (chosen) chosen->Release();
      chosen = a;
      best_vram = d.DedicatedVideoMemory;
      p.name = Narrow(d.Description);
      p.vendor = d.VendorId;
      p.vram_mb = d.DedicatedVideoMemory >> 20;
      p.budget_mb = p.vram_mb;
      if (wanted_index >= 0) break;
    } else {
      a->Release();
    }
  }
  factory->Release();
  if (!chosen) return p;
  IDXGIAdapter3* a3 = nullptr;
  if (SUCCEEDED(chosen->QueryInterface(IID_PPV_ARGS(&a3)))) {
    DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
    if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) {
      p.budget_mb = mi.Budget >> 20;
    }
    a3->Release();
  }
  ID3D12Device* dev = nullptr;
  if (SUCCEEDED(create_device(chosen, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o)))) {
      p.rov = o.ROVsSupported != FALSE;
    }
    D3D12_FEATURE_DATA_ARCHITECTURE1 ar{};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &ar, sizeof(ar)))) {
      p.uma = ar.UMA != FALSE;
    }
    dev->Release();
    p.ok = true;
  }
  chosen->Release();
#elif defined(__linux__)
  (void)wanted_index;
  // The same question to Vulkan. The loader is opened by name: the launcher starts the game without it as well, and the
  // runtime then says what is missing.
  void* const vulkan = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!vulkan) return p;
  const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vulkan, "vkGetInstanceProcAddr"));
  const auto create = get ? reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance")) : nullptr;
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  info.pApplicationInfo = &app;
  VkInstance instance = VK_NULL_HANDLE;
  if (!create || create(&info, nullptr, &instance) != VK_SUCCESS) return p;
  const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get(instance, "vkDestroyInstance"));
  const auto list = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get(instance, "vkEnumeratePhysicalDevices"));
  const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(get(instance, "vkGetPhysicalDeviceProperties2"));
  const auto memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(get(instance, "vkGetPhysicalDeviceMemoryProperties"));
  const auto extensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(get(instance, "vkEnumerateDeviceExtensionProperties"));
  uint32_t count = 0;
  if (destroy && list && properties && memory && extensions && list(instance, &count, nullptr) == VK_SUCCESS && count) {
    std::vector<VkPhysicalDevice> devices(count);
    list(instance, &count, devices.data());
    int best = -1;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t known = 0;
      extensions(devices[i], nullptr, &known, nullptr);
      std::vector<VkExtensionProperties> names(known);
      extensions(devices[i], nullptr, &known, names.data());
      const bool core = std::any_of(names.begin(), names.end(), [](const VkExtensionProperties& e) {
        return std::strcmp(e.extensionName, VK_AMD_SHADER_CORE_PROPERTIES_EXTENSION_NAME) == 0;
      });
      VkPhysicalDeviceShaderCorePropertiesAMD units{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_AMD};
      VkPhysicalDeviceProperties2 device{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      device.pNext = core ? &units : nullptr;
      properties(devices[i], &device);
      VkPhysicalDeviceMemoryProperties heaps;
      memory(devices[i], &heaps);
      uint64_t local = 0;
      for (uint32_t h = 0; h < heaps.memoryHeapCount; ++h) {
        if (heaps.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) local = std::max<uint64_t>(local, heaps.memoryHeaps[h].size);
      }
      const auto type = device.properties.deviceType;
      const int rank = type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0;
      if (rank < best || (rank == best && (local >> 20) <= p.vram_mb)) continue;
      best = rank;
      p.name = device.properties.deviceName;
      p.vendor = device.properties.vendorID;
      p.vram_mb = p.budget_mb = local >> 20;
      // Graphics in the processor is handheld class, but not always: some have as many compute units as a card.
      const uint32_t compute_units = core ? units.shaderEngineCount * units.shaderArraysPerEngineCount * units.computeUnitsPerShaderArray : 0;
      p.uma = rank == 1 && compute_units < 16;
      p.ok = rank > 0;
    }
  }
  if (destroy) destroy(instance, nullptr);
#else
  (void)wanted_index;  // not asked: Medium is used, and the choice is the player's
#endif
  return p;
}

std::filesystem::path TuneFile() {
  const std::filesystem::path dir = LocalDataDir() / "user";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir / "autotune.ini";
}

// autotune.ini: "gpu=<name>" and "offset=<-N>" (how many tiers below the probe's pick this
// GPU has been measured to need).
struct TuneState {
  std::string gpu;
  int offset = 0;
  int dd_steps = 0;  // how many times draw distance has been shortened for this GPU
};

TuneState ReadTune() {
  std::ifstream in(TuneFile());
  std::string line;
  TuneState t;
  while (std::getline(in, line)) {
    if (line.rfind("gpu=", 0) == 0) t.gpu = line.substr(4);
    if (line.rfind("offset=", 0) == 0) t.offset = std::atoi(line.c_str() + 7);
    if (line.rfind("dd=", 0) == 0) t.dd_steps = std::atoi(line.c_str() + 3);
  }
  return t;
}

int ReadOffset(const std::string& gpu) {
  const TuneState t = ReadTune();
  return (t.gpu == gpu && t.offset < 0) ? t.offset : 0;
}

void WriteTune(const std::string& gpu, int off, int dd) {
  std::ofstream out(TuneFile(), std::ios::trunc);
  out << "gpu=" << gpu << "\noffset=" << off << "\ndd=" << dd << "\n";
}

struct Tier {
  const char* name;
  int scale;
  bool smaa;
  int aniso;
  bool msaa2x;
  int tex_soft, tex_hard, tex_rt;
};
constexpr Tier kTiers[3] = {
    {"low", 1, false, 3, false, 512, 1024, 64},
    {"medium", 1, true, 4, true, 1024, 2048, 128},
    {"high", 1, true, 5, true, 2048, 4096, 128},
};

std::mutex g_mu;
std::vector<double> g_win;  // frame intervals (ms) in the current 30 s window
std::string g_notice;
QualityPlan g_plan;
int g_offset = 0;
bool g_managed = false;

}  // namespace

QualityPlan ChooseQualityPlan(uint32_t monitor_height, const std::filesystem::path& config_path) {
  QualityPlan q;
  int idx = -1;
  try {
    std::string s = rex::cvar::GetFlagByName("d3d12_adapter");
    if (!config_path.empty()) {
      const std::string c = ConfigValue(config_path, "d3d12_adapter");
      if (!c.empty()) s = c;
    }
    if (!s.empty()) idx = std::stoi(s);
  } catch (...) {
  }
  const Probe p = ProbeAdapter(idx);
  q.gpu_name = p.name;
  q.vendor = p.vendor;
  q.vram_mb = p.vram_mb;
  q.budget_mb = p.budget_mb;
  q.uma = p.uma;
  q.rov_supported = p.rov;
  q.cores = std::max(1u, std::thread::hardware_concurrency());

  std::string requested = Lower(REXCVAR_GET(gowj_quality));
  if (!config_path.empty()) {
    const std::string c = ConfigValue(config_path, "gowj_quality");
    if (!c.empty()) requested = Lower(c);
  }
  char env[32]{};
  if (GetEnvironmentVariableA("GOWJ_QUALITY", env, sizeof(env))) requested = Lower(env);

  const bool nvidia = p.vendor == 0x10DE;
  // The native renderer only exists in the patched plugin (gpu\\patches); the stock one ignores its settings.
  // Ray tracing is part of it and brings it along.
  q.native = config_path.empty() || Lower(ConfigValue(config_path, "gowj_renderer")) != "standard" ||
             Lower(ConfigValue(config_path, "gowj_ray_tracing")) == "true";
  int base;
  std::string why;
  if (!p.ok) {
    base = 1;
    why = "GPU probe failed -> medium";
  } else if (p.uma || p.vram_mb < 3500) {
    base = 0;
    why = p.uma ? "integrated/UMA GPU (handheld class) -> low"
                : "under 3.5 GB dedicated VRAM -> low";
  } else if (p.vram_mb < 11000) {
    base = 1;
    why = "dedicated VRAM under 11 GB -> medium";
  } else {
    base = 2;
    why = "12 GB+ discrete -> high";
  }
  if (base == 2 && !q.native && !(nvidia && p.rov)) {
    base = 1;
    why += "; the standard renderer is slow on this card -> medium";
  }
  if (base == 2 && monitor_height < 1080) {
    base = 1;
    why += "; panel under 1080p -> medium";
  }

  int tier = base;
  q.source = "auto";
  if (requested == "low" || requested == "medium" || requested == "high") {
    tier = requested == "low" ? 0 : requested == "medium" ? 1 : 2;
    q.source = "override:" + requested;
    why = "gowj_quality=" + requested;
  } else {
    g_offset = ReadOffset(p.name);
    if (g_offset < 0) {
      tier = std::max(0, base + g_offset);
      q.source = "tuned(" + std::to_string(g_offset) + ")";
      why += "; lowered " + std::to_string(-g_offset) + " tier(s): 60 fps was not held earlier";
    }
  }

  const Tier& t = kTiers[tier];
  // Lighter engine settings: Low tier only (explicit, automatic or tuned), never Medium or High.
  q.low_end = tier == 0;
  if (q.low_end) {
    std::string opt = config_path.empty() ? std::string() : Lower(ConfigValue(config_path, "gowj_low_end_tweaks"));
    char e[8]{};
    if (GetEnvironmentVariableA("GOWJ_LOW_END", e, sizeof(e))) opt = e[0] == '0' ? "false" : "true";
    if (opt == "false") q.low_end = false;
  }
  q.tier = tier;
  q.tier_name = t.name;
  q.scale = t.scale;
  q.smaa = t.smaa;
  {
    // The upscaler starts from the size the game draws at and always goes to the screen's, so there is nothing to
    // choose here. "auto" leaves it off on integrated and small graphics cards, which have no time to spare for it,
    // and when the game already draws as many lines as the screen has: then it would only cost speed.
    std::string up = config_path.empty() ? std::string() : Lower(ConfigValue(config_path, "gowj_upscaler"));
    // Not a choice but the default of older versions, turned into "auto" right after this (gowj_app.h).
    if (!config_path.empty() && !ConfigValue(config_path, "gowj_upscale_quality").empty()) up = "auto";
    const int drawn = config_path.empty() ? 0 : 720 * std::atoi(ConfigValue(config_path, "draw_resolution_scale_x").c_str());
    if ((base == 0 || drawn >= int(monitor_height)) && (up.empty() || up == "auto")) q.upscaler_override = "off";
  }
  q.fsr = true;
  q.aniso = t.aniso;
  q.msaa2x = t.msaa2x;
  q.tex_rt_mb = t.tex_rt;
  q.tex_hard_mb = t.tex_hard;
  const int cap = int(std::max<uint64_t>(256, p.budget_mb * 45 / 100));
  q.tex_hard_mb = std::min(t.tex_hard, cap);
  q.tex_soft_mb = std::min(t.tex_soft, q.tex_hard_mb / 2);
  const int cores_q = int(q.cores / 4);
  q.pso_threads = tier == 0 ? std::clamp(cores_q, 1, 2) : std::clamp(cores_q, 2, 3);
  q.rov = nvidia && p.rov && !q.native;
  q.reason = why;
  g_plan = q;
  q.summary = fmt::format(
      "QUALITY gpu='{}' vendor={:04X} vram={}MB budget={}MB uma={} rov={} cores={} monitor_h={} "
      "-> tier={} ({}) scale={} smaa={} aniso={} msaa2x={} tex={}/{}/{}MB pso_threads={} rov_path={} "
      "native={} [{}: {}]",
      q.gpu_name, q.vendor, q.vram_mb, q.budget_mb, q.uma, q.rov_supported, q.cores,
      monitor_height, q.tier, q.tier_name, q.scale, q.smaa, q.aniso, q.msaa2x, q.tex_soft_mb,
      q.tex_hard_mb, q.tex_rt_mb, q.pso_threads, q.rov, q.native, q.source, q.reason);
  return q;
}

// ---- tuner ---------------------------------------------------------------------------
// Steps DOWN only. A window is 30 s of guest frames, collected only while the game is the
// foreground window and 75 s after boot (load screens). The median frame interval is the
// test: the pacer holds 16.67 ms when 60 fps is met, so a median over 18.5 ms means the
// game cannot hold 60, and a p95 over 20 ms means more than 5% of frames miss it. Three consecutive failing windows (90 s) lower the tier for the next
// launch - one window would trip on a long cutscene/movie.
void QualityNoteFrame(uint64_t interval_us) {
  if (interval_us < 4000 || interval_us > 2000000) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_win.size() < 20000) g_win.push_back(interval_us / 1000.0);
}

int QualityDrawDistanceSteps(const std::string& gpu) {
  const TuneState t = ReadTune();
  return (t.gpu == gpu && t.dd_steps > 0) ? std::min(t.dd_steps, 2) : 0;
}

std::string QualityOverlayLine() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_notice.empty()) return g_notice;
  if (g_plan.gpu_name.empty()) return "";
  return std::string("quality: ") + g_plan.tier_name + " (" + g_plan.source + ")";
}

void QualityStartTuner(const QualityPlan& plan, bool managed) {
  static bool started = false;
  if (started) return;
  started = true;
  g_managed = managed;
  if (!managed || plan.source.rfind("override", 0) == 0) {
    REXLOG_INFO("QUALITY tuner off (managed={} tier={} source={})", managed, plan.tier,
                plan.source);
    return;
  }
#ifdef _WIN32  // it is fed by the frame times of the D3D12 presenter hooks
  std::thread([plan] {
    const DWORD pid = GetCurrentProcessId();
    ULONGLONG t0 = GetTickCount64() + 75000;  // skip boot / first load
    int fails = 0;
    bool fg_ok = true;
    ULONGLONG win_start = t0;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_win.clear();
    }
    for (;;) {
      Sleep(1000);
      const ULONGLONG now = GetTickCount64();
      DWORD fpid = 0;
      GetWindowThreadProcessId(GetForegroundWindow(), &fpid);
      if (fpid != pid) fg_ok = false;
      if (now < t0) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_win.clear();
        win_start = now;
        continue;
      }
      if (now - win_start < 30000) continue;
      std::vector<double> w;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        w.swap(g_win);
      }
      const bool valid = fg_ok && w.size() > 600;
      win_start = now;
      fg_ok = true;
      if (!valid) {
        fails = 0;
        continue;
      }
      std::sort(w.begin(), w.end());
      const double p50 = w[w.size() / 2];
      const double p99 = w[std::min(w.size() - 1, size_t(w.size() * 0.99))];
      const double p95 = w[std::min(w.size() - 1, size_t(w.size() * 0.95))];
      // p50: cannot hold 60 at all. p95: holds it on average but more than 1 frame in 20 is
      // late (a 33 ms miss under the 60 Hz pacer) - the "drops in heavy scenes" case that a
      // median never sees (measured High on the 5070 Ti stuttered, Low did not).
      const bool miss = p50 > 18.5 || p95 > 20.0;
      fails = miss ? fails + 1 : 0;
      REXLOG_INFO("QUALITY window: {} frames p50={:.1f}ms p95={:.1f}ms p99={:.1f}ms -> {} (fails={})",
                  w.size(), p50, p95, p99, miss ? "below 60fps" : "ok", fails);
      if (fails >= 3) {
        const TuneState cur = ReadTune();
        const int dd = cur.gpu == plan.gpu_name ? cur.dd_steps : 0;
        std::string msg;
        int new_off = std::min(g_offset, 0);
        int new_dd = dd;
        if (dd < 2) {
          // First step: draw less far. It costs the least picture and often fixes a CPU-bound scene.
          new_dd = dd + 1;
          msg = "60 fps not held - draw distance will be shortened on next launch";
        } else if (plan.tier > 0) {
          new_off = new_off - 1;
          new_dd = 0;  // the lower tier starts again from its own draw distance
          msg = std::string("60 fps not held at ") + plan.tier_name + " - quality will be lowered on next launch";
        } else {
          REXLOG_INFO("QUALITY lowest tier and shortest draw distance already in use");
          return;
        }
        WriteTune(plan.gpu_name, new_off, new_dd);
        {
          std::lock_guard<std::mutex> lk(g_mu);
          g_notice = msg;
        }
        REXLOG_WARN("QUALITY {} (offset {} dd {} saved)", msg, new_off, new_dd);
        return;  // one step per session; the next launch re-measures
      }
    }
  }).detach();
#endif
}

}  // namespace rex::glue
