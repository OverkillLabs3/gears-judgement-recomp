/**
 * @file        gowj_render_scale.cpp
 * @brief       Host-controlled guest render resolution
 * @copyright   BSD 3-Clause License
 */

#include "gowj_render_scale.h"
#include "gowj_aim.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>

// 0 = leave the guest's own computed value alone (its 1280x720 default).
REXCVAR_DEFINE_INT32(gowj_render_width, 0, "Display",
                     "Render width the guest engine allocates its back buffer at "
                     "(0 = the game's own 720p default). This is the guest's real "
                     "render resolution, not an upscale: the engine's whole render "
                     "pipeline derives its target sizes from it.");
REXCVAR_DEFINE_INT32(gowj_render_height, 0, "Display",
                     "Render height the guest engine allocates its back buffer at "
                     "(0 = the game's own 720p default).");

REXCVAR_DEFINE_STRING(gowj_screen_shape, "auto", "Display",
                      "Shape of the picture: auto = that of your screen, wider (21:9, 32:9) or taller (16:10) than the "
                      "console's, or 16:9. Takes effect at the next start.");

namespace {
// Across by up in the game's own 720p terms. gowj_app.h puts the screen's size into the environment.
struct Shape {
  uint32_t width = 1280, height = 720;
};
const Shape& PictureShape() {
  static const Shape shape = [] {
    Shape s;
    const char *w = std::getenv("GOWJ_TARGET_W"), *h = std::getenv("GOWJ_TARGET_H");
    const double across = w ? std::atof(w) : 0, up = h ? std::atof(h) : 0;
    if (REXCVAR_GET(gowj_screen_shape) != "auto" || across <= 0 || up <= 0) return s;
    const double ratio = across / up;
    // The console's picture memory holds 2560x720, which is 32:9; the engine wants multiples of 8.
    if (ratio > 1.79) s.width = std::clamp(uint32_t(std::lround(720 * ratio / 8)) * 8, 1280u, 2560u);
    else if (ratio < 1.76) s.height = std::clamp(uint32_t(std::lround(1280 / ratio / 8)) * 8, 720u, 960u);
    return s;
  }();
  return shape;
}

// Log the first substitution per axis, so a boot either proves the override
// reached the guest or proves it never fired - a silent no-op here is exactly the
// kind of change that previously let a build claim a resolution it did not have.
void LogOnce(bool& logged, const char* what, uint32_t from, uint32_t to) {
  if (logged) return;
  logged = true;
  REXLOG_WARN("gowj RESSCALE guest {} {} -> {}", what, from, to);
}

// What the engine itself computed, remembered on every store so the reads that
// follow in the SAME guest function can still ask the original question.
// sub_82990A28 ends with `if (stored_width != 1280) { ... = 800x800 ... }` - a
// stock-vs-nonstandard guard. Once the store is overridden that guard fires for
// every custom resolution and puts the engine on its fallback path, so the
// comparison has to be fed the pre-override value (measured with the
// guard live, a 2560x1440 target showed the frame tiled H/720 times).
uint32_t g_guest_width = 0;
uint32_t g_guest_height = 0;
}  // namespace

extern "C" void GowjPictureShape(uint32_t* width, uint32_t* height) {
  *width = PictureShape().width;
  *height = PictureShape().height;
}

extern "C" uint32_t GowjGuestRenderWidth(uint32_t guest_value) {
  g_guest_width = guest_value;
  const int32_t w = REXCVAR_GET(gowj_render_width);
  static bool logged = false;
  const uint32_t to = w < 256 ? (PictureShape().width == 1280 ? guest_value : PictureShape().width) : static_cast<uint32_t>(w);
  if (to != guest_value) LogOnce(logged, "width", guest_value, to);
  return to;
}

extern "C" uint32_t GowjGuestRenderHeight(uint32_t guest_value) {
  g_guest_height = guest_value;
  const int32_t h = REXCVAR_GET(gowj_render_height);
  static bool logged = false;
  const uint32_t to = h < 128 ? (PictureShape().height == 720 ? guest_value : PictureShape().height) : static_cast<uint32_t>(h);
  if (to != guest_value) LogOnce(logged, "height", guest_value, to);
  return to;
}

extern "C" uint32_t GowjGuestOriginalWidth(uint32_t as_stored) {
  return g_guest_width ? g_guest_width : as_stored;
}

extern "C" uint32_t GowjGuestOriginalHeight(uint32_t as_stored) {
  return g_guest_height ? g_guest_height : as_stored;
}

// tools/patch_game_patches.py, id 6. across : up is 1 : width / height when the engine keeps the angle across.
extern "C" void GowjWidenView(double* across, double* up) {
  constexpr double kGame = 1280.0 / 720.0;
  if (*across != 1.0 || *up <= kGame * 1.005) return;
  *across = kGame / *up;
  *up = kGame;
}

// id 7: the corners of a wide picture get as dark as those of a 16:9 one.
extern "C" double GowjWideVignette(double strength) {
  constexpr double kGame = 1280.0 / 720.0;
  const double ratio = double(PictureShape().width) / PictureShape().height;
  if (ratio <= kGame * 1.005) return strength;
  return strength * (1.0 + kGame * kGame) / (1.0 + ratio * ratio);
}

// id 8. GOWJ_TOUR="<frames before it starts> <frames per view>": the camera visits a grid of places around the player and
// looks in all directions, so that everything loaded is drawn once.
extern "C" void GowjTourView(unsigned char* base, [[maybe_unused]] unsigned place, unsigned aim) {
#ifdef GOWJ_DEV_TOOLS
  static const char* setting = std::getenv("GOWJ_TOUR");
  if (!setting)
#endif
  {
    const auto angle = [&](unsigned at) { return int32_t(uint32_t(base[at]) << 24 | uint32_t(base[at + 1]) << 16 | uint32_t(base[at + 2]) << 8 | base[at + 3]); };
    return rex::glue::AimView(angle(aim), angle(aim + 4));
  }
#ifdef GOWJ_DEV_TOOLS
  static int wait = 0, each = 0, frame = 0;
  static float from[3];
  if (!each && std::sscanf(setting, "%d%*c%d", &wait, &each) != 2) return;
  const auto load = [&](unsigned at) {
    const unsigned char* p = base + at;
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  const auto store = [&](unsigned at, uint32_t v) {
    unsigned char* p = base + at;
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
  };
  if (++frame < wait) return;
  if (frame == wait) {
    for (int i = 0; i < 3; ++i) from[i] = std::bit_cast<float>(load(place + i * 4));
    REXLOG_WARN("TOUR starts at {:.0f} {:.0f} {:.0f}", from[0], from[1], from[2]);
  }
  static constexpr float kFar[] = {0, 500, 1200, 2500, 4500, 8000, 13000};
  static constexpr float kUp[] = {60, 500, 2200};
  constexpr int kAround = 8, kYaw = 6, kPlaces = (1 + 6 * kAround) * 3, kViews = kPlaces * kYaw;
  const int view = (frame - wait) / each;
  if (view >= kViews) {
    if (view == kViews && (frame - wait) % each == 0) REXLOG_WARN("TOUR done after {} views", kViews);
    if (frame > wait + (kViews + 150) * each) std::_Exit(0);  // the last shaders have been stored by now
    return;
  }
  const int yaw = view % kYaw, at = view / kYaw, height = at % 3, spot = at / 3;
  const int ring = spot ? (spot - 1) / kAround + 1 : 0;
  const float turn = spot ? 6.2831853f * (float((spot - 1) % kAround) + (ring & 1) * 0.5f) / kAround : 0.0f;
  const float to[3] = {from[0] + kFar[ring] * std::cos(turn), from[1] + kFar[ring] * std::sin(turn), from[2] + kUp[height]};
  for (int i = 0; i < 3; ++i) store(place + i * 4, std::bit_cast<uint32_t>(to[i]));
  static constexpr int kDown[] = {0, -2500, -7000};  // 65536 = a full turn
  store(aim, uint32_t(kDown[height]));
  store(aim + 4, uint32_t(yaw * 65536 / kYaw));
  store(aim + 8, 0);
#endif
}
