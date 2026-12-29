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
  float near_plane = 10;
};

// cvar gowj_frame_warp_test and what it needs.
bool WarpWanted();
// The warp of finished frames, which is off while frame generation turns its pictures itself.
bool WarpEnabled();
// Records the warp when the aim has moved since the picture was drawn. False: show the picture as it is.
// Changes the descriptor heaps and the compute root signature.
bool WarpRecord(ID3D12Device* device, ID3D12GraphicsCommandList* list, const WarpFrame& frame);
// The same for a picture of frame generation, by a turn that is known (null for none). Everything in which `picture` differs
// from `plain` (the HUD) is laid over it unturned. `id`: the frame, whose other pictures share the work. All in the non-pixel SRV state, the output as UAV.
bool WarpPicture(ID3D12Device* device, ID3D12GraphicsCommandList* list, const WarpFrame& frame, const float* move,
                 ID3D12Resource* picture, ID3D12Resource* plain, uint64_t id);
// "Reflex 2" or "On" after the first warp, else "".
const char* WarpName();

}  // namespace rex::graphics::d3d12::gowj
