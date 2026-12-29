#pragma once
// Frame generation: AMD's FSR frame generation, which runs on every card (its machine learning version where the
// card has one). A picture is made up between every two of the game's and AMD's swap chain paces them.
#include <cstdint>

#include <rex/ui/d3d12/d3d12_api.h>

namespace rex::graphics::d3d12::gowj {

struct FrameGenInput {
  ID3D12Resource* depth = nullptr;   // SRV state, inverted depth (1 - z)
  ID3D12Resource* motion = nullptr;  // SRV state, render-size RG16F pixels, current -> previous
  uint32_t render_w = 0, render_h = 0;
  float jitter_x = 0, jitter_y = 0;
  float near_plane = 10, far_plane = 8000, fov_y = 1;
  float right[3] = {}, up[3] = {}, forward[3] = {}, position[3] = {};
  bool reset = false;
};

// The swap chain is AMD's: decided when the window is made (cvar gowj_frame_generation).
bool FrameGenActive();
// Hands over a finished frame of the game, on its command list.
void FrameGenPrepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, const FrameGenInput& input);
void* FfxFunctions();  // ffxFunctions of the loaded library, or null (gowj_fsr.cpp)

}  // namespace rex::graphics::d3d12::gowj
