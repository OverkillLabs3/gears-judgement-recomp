#pragma once
// Frame warp: turns a finished picture to where the player aims by the time it is shown.
#include <cstdint>

#include <rex/ui/d3d12/d3d12_api.h>

namespace rex::graphics::d3d12::gowj {

struct WarpFrame {
  ID3D12Resource* color = nullptr;   // SRV state, output size, without the HUD
  ID3D12Resource* depth = nullptr;   // SRV state, inverted depth (1 - z), render size
  ID3D12Resource* output = nullptr;  // UAV state
  uint32_t width = 0, height = 0, depth_width = 0, depth_height = 0;
  const float* view_projection = nullptr;  // of the picture, row vectors
};

// cvar gowj_frame_warp and an aim to follow.
bool WarpEnabled();
// Records the warp when the aim has moved since the picture was drawn. False: show the picture as it is.
// Changes the descriptor heaps and the compute root signature.
bool WarpRecord(ID3D12Device* device, ID3D12GraphicsCommandList* list, const WarpFrame& frame);
// "Reflex 2" or "own" after the first warp, else "".
const char* WarpName();

}  // namespace rex::graphics::d3d12::gowj
