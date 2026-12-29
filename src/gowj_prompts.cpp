// gowj - the buttons in the game's icons ("hold X" next to a weapon on the ground and the like).
//
// They are part of the pictures, so the text settings that name keys everywhere else do not reach them. The pictures
// are found in the console's memory by their contents and redrawn there (gowj_button_art.cpp): as the player's keys while
// keyboard and mouse are in use, as PlayStation buttons with a PlayStation controller, and as the game has them otherwise.
// A change of device takes effect at once. The graphics side sees the write like one of the game's own.

#include "gowj_prompts.h"

#include "gowj_button_art.h"
#include "gowj_native_input.h"
#include "gowj_platform.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>
#include <rex/thread/mutex.h>

REXCVAR_DECLARE(std::string, gowj_prompts);

namespace rex::glue {

bool PadIsPlayStation() { return rex::cvar::GetFlagByName("pad_style") == "playstation"; }

namespace {

struct Found {
  size_t texture;
  uint32_t address;
  std::vector<uint8_t> original, now;
  ButtonStyle style = ButtonStyle::kXbox;
};

ButtonStyle Wanted() {
  const std::string& mode = REXCVAR_GET(gowj_prompts);
  if (mode == "keyboard") return ButtonStyle::kKeyboard;
  if (mode == "controller") return ButtonStyle::kXbox;
  if (mode == "playstation") return ButtonStyle::kPlayStation;
  return GowjNativePreferKbm() ? ButtonStyle::kKeyboard : PadIsPlayStation() ? ButtonStyle::kPlayStation : ButtonStyle::kXbox;
}

bool Read(const uint8_t* from, std::vector<uint8_t>* to, size_t bytes) {
  to->resize(bytes);
  uint8_t* const out = to->data();
  return Guarded([&] { std::memcpy(out, from, bytes); });
}

// Looks through the console's physical memory for the textures that are not known yet.
void Search(uint8_t* membase, std::vector<Found>* found) {
  bool have[16] = {};
  for (const Found& f : *found) have[f.texture] = true;
  uint8_t* const end = membase + 0x100000000ull;
  MEMORY_BASIC_INFORMATION mbi{};
  for (uint8_t* p = membase + 0xA0000000ull; p < end && VirtualQuery(p, &mbi, sizeof(mbi)); p = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize) {
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) || (mbi.Protect & 0xFF) == PAGE_NOACCESS) continue;
    uint8_t* const region_end = std::min(end, static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize);
    for (uint8_t* slice = p; slice < region_end; slice += 4u << 20) {
      uint8_t* const slice_end = std::min(region_end, slice + (4u << 20));
      std::pair<uint8_t*, size_t> hits[8];
      size_t count = 0;
      Guarded([&] {
        for (uint8_t* page = slice; page < slice_end; page += 4096)
          for (size_t i = 0; i < kIconTextureCount; ++i)
            if (!have[i] && count < 8 && std::memcmp(page + kIconTextures[i].mark_at, kIconTextures[i].mark, 16) == 0) hits[count++] = {page, i};
      });
      for (size_t h = 0; h < count; ++h) {
        const auto [page, i] = hits[h];
        Found f{i, uint32_t(page - membase)};
        if (have[i] || size_t(end - page) < kIconTextures[i].bytes || !Read(page, &f.original, kIconTextures[i].bytes)) continue;
        if (XXH3_64bits(f.original.data(), f.original.size()) != kIconTextures[i].hash) continue;
        f.now = f.original;
        have[i] = true;
        found->push_back(std::move(f));
      }
      Sleep(0);
    }
  }
}

bool Apply(uint8_t* membase, Found* f, ButtonStyle style, const std::string keys[kButtonCount]) {
  std::vector<uint8_t> next = f->original;
  DrawButtons(f->texture, style, keys, &next);
  uint8_t* const to = membase + f->address;
  if (auto* memory = rex::Runtime::instance() ? rex::Runtime::instance()->memory() : nullptr)
    memory->TriggerPhysicalMemoryCallbacks(rex::thread::global_critical_region::AcquireDirect(), f->address, uint32_t(next.size()), true, false);
  const uint8_t* const from = next.data();
  const uint8_t* const before = f->now.data();
  const size_t bytes = next.size();
  const bool written = Guarded([&] {
    for (size_t at = 0; at < bytes; at += 16)
      if (std::memcmp(from + at, before + at, 16) != 0) std::memcpy(to + at, from + at, 16);
  });
  if (!written) return false;
  f->now = std::move(next);
  f->style = style;
  return true;
}

void Run(uint8_t* membase) {
  LowerThreadPriority();
  std::string keys[kButtonCount];
  if (const char* list = std::getenv("GOWJ_PROMPT_KEYS")) {
    std::string all = list;
    for (size_t i = 0, at = 0; i < kButtonCount && at <= all.size(); ++i) {
      const size_t next = std::min(all.find('|', at), all.size());
      keys[i] = all.substr(at, next - at);
      at = next + 1;
    }
  }
  std::vector<Found> found;
  ULONGLONG searched = 0, checked = 0;
  size_t said = SIZE_MAX;
  for (;; Sleep(100)) {
    const ULONGLONG now = GetTickCount64();
    if (now - checked > 2000) {  // still there? The game may have loaded something else over it
      checked = now;
      std::vector<uint8_t> memory;
      std::erase_if(found, [&](Found& f) {
        if (!Read(membase + f.address, &memory, f.now.size())) return true;
        if (memory == f.now) return false;
        if (memory != f.original) return true;
        f.now = f.original;  // loaded anew into the same place
        f.style = ButtonStyle::kXbox;
        return false;
      });
    }
    if (found.size() < kIconTextureCount && (!searched || now - searched > 10000)) {
      Search(membase, &found);
      searched = GetTickCount64();
      if (found.size() != said) REXLOG_INFO("PROMPTS {} of {} icon pictures found in {} ms", said = found.size(), kIconTextureCount, searched - now);
    }
    const ButtonStyle style = Wanted();
    int changed = 0;
    for (Found& f : found)
      if (f.style != style && Apply(membase, &f, style, keys)) ++changed;
    if (changed) REXLOG_INFO("PROMPTS {} pictures now show {} buttons", changed, style == ButtonStyle::kKeyboard ? "keyboard" : style == ButtonStyle::kPlayStation ? "PlayStation" : "the game's own");
  }
}

}  // namespace

void StartButtonPrompts(uint8_t* membase) {
  static std::atomic<bool> started{false};
  if (!started.exchange(true)) std::thread(Run, membase).detach();
}

}  // namespace rex::glue
