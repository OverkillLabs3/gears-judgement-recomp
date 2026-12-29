// gowj - ReXGlue Recompiled Project
//
// Host switches for the ported xenia-canary game patches
// (tools/patch_game_patches.py). The generated code asks GowjGamePatch(id)
// at each patched instruction, so every patch is a live cvar.

#include <algorithm>
#include <cmath>

#include <string>

#include "gowj_latency.h"

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DECLARE(bool, gowj_motion_blur);

REXCVAR_DEFINE_BOOL(gowj_film_grain, false, "gfx",
                    "Keep the game's animated film grain. False (default) removes it: "
                    "per-frame noise is a large part of the image 'shimmering'.");
REXCVAR_DEFINE_BOOL(gowj_game_fxaa, false, "gfx",
                    "Keep the game's own FXAA pass. False (default) disables it (sharper, "
                    "more edge aliasing). Pair true with gowj_scaling_fix for "
                    "anti-aliasing that is not blurred at draw_resolution_scale 2.");
REXCVAR_DEFINE_BOOL(gowj_scaling_fix, true, "gfx",
                    "Community Resolution Scaling Fix: makes the post-process chain "
                    "(including the game's FXAA) resolution-scaling friendly.");
REXCVAR_DEFINE_BOOL(gowj_occlusion_full_res, true, "gfx",
                    "Test hardware occlusion queries against full-resolution SceneDepthZ "
                    "instead of half-resolution SmallDepthSurface (prevents edge leaks "
                    "and geometry popping).");

REXCVAR_DEFINE_BOOL(gowj_even_time, true, "perf",
                    "Even out the time step the game moves everything by. The frames are shown at an even pace, but "
                    "the game measures them a third longer or shorter than they are.");

// The game reads its clock at the start of a frame, right after waiting for the threads behind it, so its time step
// carries all the unrest of that wait: 5 to 14 ms for frames that are shown every 10 ms, and everything on the screen
// moves in uneven steps. Here the game gets the typical step instead. What it was given and what has passed are kept
// together, so its time neither runs ahead nor falls behind. A hitch or a new frame rate is passed on as it is.
static double EvenTimeStep(double seconds);
#ifdef GOWJ_DEV_TOOLS
static void NoteStep(double in, double out) {
  static std::string a, b;
  static int n = 0;
  if (n < 40) a += std::to_string(int(in * 1e4 + 0.5)) + " ", b += std::to_string(int(out * 1e4 + 0.5)) + " ";
  if (++n < 240) return;
  REXLOG_WARN("EVEN tick: measured {}| given {}", a, b);
  a.clear();
  b.clear();
  n = 0;
}
#endif
extern "C" double GowjTimeStep(double seconds) {
  // The time from the start of the last frame to the start of this one, both taken right after the wait for the low latency.
  static uint64_t last = 0;
  const uint64_t begun = rex::glue::LatencyBeginFrame();
  const double since = REXCVAR_GET(gowj_even_time) && last && begun > last ? double(begun - last) * 1e-6 : 0;
  last = begun;
  const double step = since > 0 && since < 0.1 ? std::max(since, 0.0005) : EvenTimeStep(seconds);
#ifdef GOWJ_DEV_TOOLS
  NoteStep(seconds, step);
#endif
  return step;
}

static double EvenTimeStep(double seconds) {
  static double typical = 0, owed = 0;
  static int odd = 0;
  if (!REXCVAR_GET(gowj_even_time) || !(seconds > 0) || seconds > 0.1) {
    typical = owed = 0;
    return seconds;
  }
  const bool off = typical == 0 || seconds > typical * 2 || seconds < typical * 0.4;
  odd = off ? odd + 1 : 0;
  if (typical == 0 || odd > (seconds < typical ? 1 : 2)) {
    // A new frame rate. What is still owed, or was given too early, is settled as far as one step allows.
    typical = seconds;
    owed += seconds;
    const double step = std::clamp(owed, seconds * 0.5, seconds * 1.5);
    owed -= step;
    return step;
  }
  if (!off) typical += (seconds - typical) * 0.06;
  owed += seconds;
  double step = typical + (owed - typical) * 0.15;
  if (seconds > typical * 2) step = owed;  // a hitch has passed already
  // Never zero or less, whatever came before: the engine stops for good at a negative step.
  step = std::max(step, std::min(typical, seconds) * 0.5);
  owed -= step;
  return step;
}

extern "C" int GowjGamePatch(int id) {
  switch (id) {
    case 1: return !REXCVAR_GET(gowj_film_grain);
    case 2: return REXCVAR_GET(gowj_scaling_fix);
    case 3: return !REXCVAR_GET(gowj_game_fxaa);
    case 4: return !REXCVAR_GET(gowj_motion_blur);
    case 5: return REXCVAR_GET(gowj_occlusion_full_res);
    default: return 0;
  }
}
