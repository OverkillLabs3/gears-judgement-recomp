#pragma once
// Frame generation: pictures made up between every two of the game's, by DLSS (NVIDIA, gowj_dlssg.cpp) or by AMD's FSR
// frame generation, which runs on every card (its machine learning version where the card has one). The game executable
// owns the timing: it asks for each picture and shows them evenly (gowj_fsr.cpp).
#include <cstdint>

#include <wrl/client.h>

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
  // Row by row, relative to the camera; translation = how the world moved against it since the last frame.
  const float* view_projection = nullptr;
  const float* previous_view_projection = nullptr;
  const float* translation = nullptr;
};

// clip and view matrices for row vectors, of the inverted depth. All 4x4, row by row.
struct FrameGenCamera {
  float view_to_clip[16], clip_to_view[16], clip_to_prev[16], prev_to_clip[16];
};

// A finished frame of the game, kept until its pictures have been shown.
struct FrameGenFrame {
  Microsoft::WRL::ComPtr<ID3D12Resource> depth, motion;  // non-pixel SRV state
  FrameGenInput in;  // without its pointers
  float view_projection[16] = {};
  FrameGenCamera camera;
  float milliseconds = 16;
  bool reset = false;
  uint64_t id = 0;
};

bool InvertMatrix(const double m[16], double out[16]);  // gowj_upscale.cpp

// Decided when the window is made (cvars gowj_frame_generation and gowj_frame_generation_dlss).
bool FrameGenActive();
// Hands over a finished frame of the game, on its command list.
void FrameGenPrepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, const FrameGenInput& input);
void* FfxFunctions();  // ffxFunctions of the loaded library, or null (gowj_fsr.cpp)

}  // namespace rex::graphics::d3d12::gowj
