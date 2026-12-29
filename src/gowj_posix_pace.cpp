// gowj - the rhythm of the frames outside Windows.
//
// The same rules as PaceToGrid in gowj_perf_watch.cpp, which explains them: a frame limit is kept as an even spacing, and
// without one a frame that comes much earlier than those before it waits a moment. The runtime calls in here for every
// finished frame of the game, on the thread that executes its graphics commands.

#ifndef _WIN32

#include "gowj_perf_watch.h"

#include <time.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/presenter.h>

#include "gowj_fps_unlock.h"
#include "gowj_overlay.h"
#include "gowj_platform.h"
#include "gowj_quality.h"

REXCVAR_DEFINE_INT32(gowj_pace_hz, 60, "perf",
                     "Frame limit in frames per second (0 = no limit). A frame that misses its slot is released at once "
                     "and skips it, so this cannot push a heavy scene down to half the rate.");
REXCVAR_DEFINE_BOOL(gowj_pace_smooth, true, "perf",
                    "Keep an even rhythm when the frame rate is unlocked, or below its limit: a frame that comes much "
                    "earlier than the ones before it waits a moment. False = release every frame at once.");

namespace {

uint64_t NowUs() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000000 + uint64_t(t.tv_nsec) / 1000;
}

// Sleeps to just before the moment and spins the rest.
void WaitUntil(uint64_t target) {
  constexpr uint64_t kSpinUs = 150;
  for (uint64_t now = NowUs(); now + kSpinUs < target; now = NowUs()) {
    const uint64_t wait = target - kSpinUs - now;
    timespec t{time_t(wait / 1000000), long(wait % 1000000) * 1000};
    if (nanosleep(&t, nullptr) != 0 && errno != EINTR) break;
  }
  while (NowUs() < target) {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
  }
}

// How long frames take at the moment; see gowj_perf_watch.cpp.
struct TypicalInterval {
  double us = 0;
  uint64_t last = 0;
  int early = 0;

  // Before a frame that is ready now is held back. False when it should not be: several early ones in a row are a
  // lighter scene, not unrest.
  bool Hold(uint64_t now) {
    if (++early < 8) return true;
    us = std::min(us, double(now - last));
    return false;
  }
  void Released(uint64_t now) {
    if (last) {
      const double took = double(now - last);
      us = us == 0 ? took : us + (std::min(took, 2 * us) - us) * 0.1;  // a hitch counts as one long frame
    }
    last = now;
  }
  uint64_t Earliest() const { return uint64_t(us * 0.95); }
};

TypicalInterval g_typical;
uint64_t g_due = 0;

void Pace() {
  const int32_t hz = REXCVAR_GET(gowj_pace_hz);
  const bool smooth = REXCVAR_GET(gowj_pace_smooth);
  uint64_t now = NowUs();
  if ((hz <= 0 && !smooth) || g_due == 0) {
    g_due = now;
    g_typical.Released(now);
    return;
  }
  const uint64_t limit = hz > 0 ? (1000000 + uint32_t(hz) / 2) / uint32_t(hz) : 0;
  uint64_t interval = smooth ? std::max(g_typical.Earliest(), limit) : limit;
  g_due += interval;
  if (now < g_due && interval > limit && !g_typical.Hold(now)) {
    interval = std::max(g_typical.Earliest(), limit);
    g_due = g_typical.last + interval;
  }
  if (now >= g_due) {
    // Late: released at once, and the next slot counts from here.
    g_typical.early = 0;
    g_due = now;
  } else {
    WaitUntil(g_due);
    now = NowUs();
    if (now - g_due >= interval) g_due = now;
  }
  g_typical.Released(now);
}

// A line in the log every ten seconds: what the player got.
void Report(uint64_t now, uint64_t interval) {
  static std::vector<uint32_t> times;
  static uint64_t since = now;
  times.push_back(uint32_t(std::min<uint64_t>(interval, UINT32_MAX)));
  if (now - since < 10000000 || times.size() < 2) return;
  uint32_t uneven = 0;
  for (size_t i = 1; i < times.size(); ++i) uneven += std::max(times[i], times[i - 1]) > 1.3 * std::min(times[i], times[i - 1]);
  std::sort(times.begin(), times.end());
  const auto at = [&](double share) { return double(times[size_t(double(times.size() - 1) * share)]) / 1000; };
  REXLOG_INFO("FRAMES fps={:.1f} ms p50={:.2f} p90={:.2f} p99={:.2f} max={:.1f} uneven={:.1f}%",
              double(times.size()) * 1e6 / double(now - since), at(0.5), at(0.9), at(0.99), at(1),
              100.0 * uneven / double(times.size() - 1));
  times.clear();
  since = now;
}

void FrameFinished() {
  Pace();
  static uint64_t last = 0;
  const uint64_t now = NowUs();
  if (last) {
    rex::glue::OverlayNoteFrame(1, now - last);
    rex::glue::SyncPictureSettings();
    rex::glue::QualityNoteFrame(now - last);
    Report(now, now - last);
  }
  last = now;
}

}  // namespace

namespace rex::glue {

void InstallPerfWatch() {
  InstallFpsUnlock();
  rex::ui::Presenter::guest_frame_finished.store(&FrameFinished, std::memory_order_release);
}

}  // namespace rex::glue

#endif
