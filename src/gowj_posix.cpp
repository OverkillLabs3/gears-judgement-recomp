// gowj - what the Vulkan build does not have yet.
//
// The overlay, the in-game menu, SMAA, FSR and the frame limiter are drawn or timed through the D3D12
// presenter. These take their place outside Windows, so the shared sources need no conditions.

#ifndef _WIN32

#include <rex/cvar.h>

#include "gowj_overlay.h"

REXCVAR_DEFINE_BOOL(gowj_pace_smooth, true, "perf", "Even rhythm of the frames. Windows only so far.");
REXCVAR_DEFINE_INT32(gowj_pace_hz, 60, "perf",
                     "Frame limit the engine's own cap follows. 0 = no cap. The display's vsync paces the frames.");
REXCVAR_DEFINE_BOOL(gowj_smaa, true, "gfx", "Not in the Vulkan build yet.");
REXCVAR_DEFINE_BOOL(gowj_fsr, true, "gfx", "Not in the Vulkan build yet.");
REXCVAR_DEFINE_DOUBLE(gowj_fsr_sharpness, 0.5, "gfx", "Not in the Vulkan build yet.");
REXCVAR_DEFINE_BOOL(gowj_show_fps, false, "gfx", "Not in the Vulkan build yet.");

namespace rex::glue {

void OverlayNoteFrame(size_t, uint64_t) {}
void OverlaySetConfigPath(const std::filesystem::path&) {}
bool OverlayMenuOpen() { return false; }
bool OverlayKey(rex::ui::VirtualKey, bool) { return false; }
void OverlayMouse(int, int) {}
void OverlayMouseButton(int, bool) {}
void OverlayMouseWheel(float) {}

}  // namespace rex::glue

#endif
