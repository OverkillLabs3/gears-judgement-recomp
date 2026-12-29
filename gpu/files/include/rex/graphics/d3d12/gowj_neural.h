#pragma once
// DLSS 5 Neural Rendering: NVIDIA's model relights and refines the finished picture. The model
// (nvngx_dlssnr.dll) is not part of this project: the player puts their own copy next to the game.
#include <cstdint>

#include <rex/ui/d3d12/d3d12_api.h>

namespace rex::graphics::d3d12::gowj {

struct NeuralFrame {
  ID3D12Resource* picture = nullptr;  // UAV state, R16G16B16A16_FLOAT with display-encoded colour; changed in place
  ID3D12Resource* depth = nullptr;    // SRV state, inverted depth (1 - z), render size
  ID3D12Resource* motion = nullptr;   // SRV state, RG16F render pixels, current -> previous
  uint32_t width = 0, height = 0, render_w = 0, render_h = 0;
  bool reset = false;
};

bool NeuralEnabled();  // cvar gowj_neural
// Changes the descriptor heaps and the compute root signature.
void NeuralRecord(ID3D12Device* device, ID3D12GraphicsCommandList* list, const NeuralFrame& frame);

}  // namespace rex::graphics::d3d12::gowj
