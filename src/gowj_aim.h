// Where the camera would stand by now: the frame warp turns a finished picture to it. See gowj_aim.cpp.
#pragma once

#include <cstdint>

namespace rex::glue {

// From the game's look code: the mouse turns frame `frame` by `units` (engine units) on axis 0 (yaw) or 1 (pitch).
void AimMouse(int axis, uint64_t frame, double units);
// The right stick as frame `frame` read it, -1..1.
void AimStick(uint64_t frame, double x, double y);
bool AimStickHeld();
// From the game's thread when it sets the camera of the frame it works on: where that looks, 65536 units a turn.
void AimView(int pitch, int yaw);
// Frame `frame` was finished with this camera: ViewProjection matrix and camera translation (20 floats).
void AimCamera(uint64_t frame, const float* camera);
// Which of the game's frames a finished one with this camera is; `counted` is the number it was counted as.
uint64_t AimFrame(uint64_t counted, const float* view_projection);
// The turn from the camera of a picture to the one of the moment `when` (performance counter, seconds) as a 4x4 matrix. The
// picture lies `before` frames (0..1) in front of finished frame `frame`. False: nothing to turn.
bool AimTurn(uint64_t frame, const float* view_projection, double before, double when, float* target);
// Hands the frame warp in the graphics plugin its view of the newest aim.
void AimConnect();

}  // namespace rex::glue
