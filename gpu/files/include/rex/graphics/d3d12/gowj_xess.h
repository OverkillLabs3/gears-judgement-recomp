#pragma once
#include <cstdint>

#include <rex/ui/d3d12/d3d12_api.h>

namespace rex::graphics::d3d12::gowj {

struct XessEval {
  ID3D12Resource* color = nullptr;   // SRV state
  ID3D12Resource* depth = nullptr;   // SRV state, inverted depth (1 - z)
  ID3D12Resource* motion = nullptr;  // SRV state, render-size RG16F pixels, current -> previous
  ID3D12Resource* output = nullptr;  // UAV state
  uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
  float jitter_x = 0, jitter_y = 0;  // render pixels
  bool reset = false;
  int quality = 2;  // 0 performance, 1 balanced, 2 quality, 3 ultra performance, 5 native
};

// Loads libxess.dll from the game folder. Runs on every card with shader model 6.4.
bool XessInit(ID3D12Device* device);
bool XessEvaluate(ID3D12GraphicsCommandList* list, const XessEval& eval);

}  // namespace rex::graphics::d3d12::gowj
