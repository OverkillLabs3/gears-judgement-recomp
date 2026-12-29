// gowj - settings the Vulkan build has in another place, and the screen.

#ifndef _WIN32

#include <string>

#include <SDL3/SDL_video.h>

#include <rex/cvar.h>

#include "gowj_platform.h"

REXCVAR_DEFINE_BOOL(gowj_smaa, true, "gfx", "SMAA 1x anti-aliasing on the game's picture before upscaling.");
REXCVAR_DEFINE_BOOL(gowj_fsr, true, "gfx", "AMD FSR 1 upscaling (EASU + RCAS). False = a plain stretch.");
REXCVAR_DEFINE_DOUBLE(gowj_fsr_sharpness, 0.5, "gfx", "FSR RCAS sharpness reduction in stops: 0 = sharpest, 2 = softest.");
// The launcher's setting for G-Sync and FreeSync has the name it has in the D3D12 backend.
REXCVAR_DEFINE_BOOL(d3d12_allow_variable_refresh_rate_and_tearing, false, "GPU",
                    "Show every frame at once instead of at the next refresh. For screens with a variable refresh rate; "
                    "on others the picture tears.");

namespace rex::glue {

bool DesktopMode(uint32_t* width, uint32_t* height, uint32_t* hz) {
  const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
  if (!mode || mode->w <= 0 || mode->h <= 0) return false;
  const float density = mode->pixel_density > 0 ? mode->pixel_density : 1;
  *width = uint32_t(float(mode->w) * density + 0.5f);
  *height = uint32_t(float(mode->h) * density + 0.5f);
  *hz = uint32_t(mode->refresh_rate + 0.5f);
  return true;
}

// Menu, launcher and settings file have the names of the Windows version; the passes are in the runtime.
void SyncPictureSettings() {
  static int smaa = -1, fsr = -1;
  static double sharpness = -1;
  if (const int on = REXCVAR_GET(gowj_smaa); on != smaa) {
    smaa = on;
    rex::cvar::SetFlagByName("vulkan_smaa", on ? "true" : "false");
  }
  if (const int on = REXCVAR_GET(gowj_fsr); on != fsr) {
    fsr = on;
    rex::cvar::SetFlagByName("present_fsr1", on ? "true" : "false");
  }
  if (const double value = REXCVAR_GET(gowj_fsr_sharpness); value != sharpness) {
    sharpness = value;
    rex::cvar::SetFlagByName("present_fsr1_sharpness", std::to_string(value));
  }
}

}  // namespace rex::glue

#endif
