#pragma once
// DLSS frame generation (NVIDIA, 2x on RTX 40, up to 4x on RTX 50), through NGX.
#include <rex/graphics/d3d12/gowj_framegen.h>

namespace rex::graphics::d3d12::gowj {

// How many pictures it can make between two frames, 0 = not possible here.
int DlssgStart(ID3D12Device* device);
// Records picture `index` of `count` (from 1). hudless: `picture` without the HUD, or null. False: it failed for good.
bool DlssgMake(ID3D12GraphicsCommandList* list, const FrameGenFrame& frame, ID3D12Resource* picture, ID3D12Resource* hudless,
               ID3D12Resource* out, bool hdr, int index, int count);

}  // namespace rex::graphics::d3d12::gowj
