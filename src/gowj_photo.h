// gowj - F10: the same view with ray tracing off and on, as two pictures (see gowj_photo.cpp).

#pragma once

struct ID3D12CommandQueue;
struct IDXGISwapChain3;

namespace rex::glue {

void PhotoStart();
// Once for every frame of the game, before the overlay and HDR; the back buffer is in PRESENT state before and after.
void PhotoPresent(IDXGISwapChain3* chain, ID3D12CommandQueue* queue);

}  // namespace rex::glue
