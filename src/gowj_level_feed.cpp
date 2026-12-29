// gowj - see gowj_level_feed.h.

#include "gowj_level_feed.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <rex/cvar.h>
#include <rex/filesystem/devices/host_path_entry.h>
#include <rex/logging.h>

#include "gowj_level.h"
#include "gowj_platform.h"

namespace rex::glue {
namespace {

std::mutex g_mutex;
std::condition_variable g_wake;
std::deque<std::filesystem::path> g_waiting;  // parts of the level that were opened and not read yet
bool g_another = false;                       // the first of them begins another level

// The map itself: the parts that are loaded later belong to it.
bool IsMap(const std::string& name) {
  return name.ends_with("_P") || name == "GearStart" || (name.starts_with("MP_") && name.find('_', 3) == name.npos);
}

// A file is read from its start: the game loads it. It keeps some open, so that opening them would not tell.
void Opened(const std::filesystem::path& path) {
  if (path.extension() != ".xxx") return;
  const std::string name = path.stem().string();
  if (name.find("_LOC_") != name.npos) return;
  const bool map = IsMap(name);
  if (!map && !name.starts_with("SP_") && !name.starts_with("SPE_") && !name.starts_with("MP_")) return;
  static std::set<std::string> known;
  static std::string current;
  std::lock_guard lock(g_mutex);
  if (map && name != current) {
    current = name;
    known.clear();
    g_waiting.clear();
    g_another = true;
  }
  if (!known.insert(name).second) return;
  g_waiting.push_back(path);
  g_wake.notify_one();
}

bool Wanted() {
  return rex::cvar::GetFlagByName("gowj_ray_quality") == "path" && rex::cvar::GetFlagByName("gowj_ray_tracing") == "true";
}

void Feed() {
  using Add = void (*)(bool, const void*, uint32_t, const float* const*, const uint32_t*, const uint8_t*, uint32_t, const void*, uint32_t);
  using Shaders = void (*)(const void*, size_t);
  HMODULE renderer = nullptr;
  Add add = nullptr;
  for (;;) {
    std::filesystem::path path;
    bool another = false;
    {
      std::unique_lock lock(g_mutex);
      g_wake.wait(lock, [] { return !g_waiting.empty(); });
      if (!Wanted() || !(renderer = GetModuleHandleA("rexgpu-xenos.dll"))) {
        g_wake.wait_for(lock, std::chrono::milliseconds(300));
        continue;
      }
      path = std::move(g_waiting.front());
      g_waiting.pop_front();
      another = std::exchange(g_another, false);
    }
    if (!add) {
      add = reinterpret_cast<Add>(GetProcAddress(renderer, "gowj_path_add"));
      const auto shaders = reinterpret_cast<Shaders>(GetProcAddress(renderer, "gowj_path_shaders"));
      const HMODULE self = GetModuleHandleW(nullptr);
      const HRSRC r = FindResourceW(self, L"LIGHTSLOTS", MAKEINTRESOURCEW(10));
      const HGLOBAL data = r ? LoadResource(self, r) : nullptr;
      if (!add || !shaders || !data) return;
      shaders(LockResource(data), SizeofResource(self, r));
    }
    std::ifstream in(path, std::ios::binary);
    const Bytes file((std::istreambuf_iterator<char>(in)), {});
    Bytes plain;
    Level level;
    if (UnpackPackage(file, &plain)) ReadLevel(plain, &level);
    // Parts with scripts and films have lamps that are only lit for a while.
    const std::string name = path.stem().string();
    if (name.ends_with("_S") || name.ends_with("_A") || name.find("Cinematic") != name.npos)
      std::erase_if(level.lamps, [](const Lamp& l) { return l.kind != kSunLamp && l.kind != kSurroundings && !(l.flags & kLampBaked); });
    if (!another && level.lamps.empty() && level.placed.empty()) continue;
    std::vector<const float*> corners;
    std::vector<uint32_t> counts;
    std::vector<uint8_t> two_sided;
    for (const Scenery& s : level.scenery) {
      corners.push_back(s.corners.data());
      counts.push_back(uint32_t(s.corners.size()));
      two_sided.push_back(s.two_sided);
    }
    add(another, level.lamps.data(), uint32_t(level.lamps.size()), corners.data(), counts.data(), two_sided.data(), uint32_t(corners.size()),
        level.placed.data(), uint32_t(level.placed.size()));
    REXLOG_WARN("LEVEL {}: {} lamps, {} things in {} places", name, level.lamps.size(), level.scenery.size(), level.placed.size());
  }
}

}  // namespace

void StartLevelFeed() {
  std::thread(Feed).detach();
  rex::filesystem::NotifyFileOpened(&Opened);
}

}  // namespace rex::glue
