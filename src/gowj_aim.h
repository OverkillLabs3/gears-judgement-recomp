// Where the camera would stand by now: the frame warp turns a finished picture to it. See gowj_aim.cpp.
#pragma once

#include <cstdint>

namespace rex::glue {

// From the game's look code: the mouse turns frame `frame` by `units` (engine units) on axis 0 (yaw) or 1 (pitch).
void AimMouse(int axis, uint64_t frame, double units);
// The right stick as frame `frame` read it, -1..1.
void AimStick(uint64_t frame, double x, double y);
bool AimStickHeld();
// Frame `frame` was finished with this camera: ViewProjection matrix and camera translation (20 floats).
void AimCamera(uint64_t frame, const float* camera);
// Hands the frame warp in the graphics plugin its view of the newest aim.
void AimConnect();

}  // namespace rex::glue
