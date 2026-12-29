// Smooths the light of path tracing with NRD (NVIDIA Real-Time Denoisers), which runs on the cards of every maker.
//
// The library only says which passes to run with which pictures; this file makes and runs them. Without it at build time
// MakeDenoiser returns nothing, and path tracing smooths its light by itself.
#pragma once

#include <d3d12.h>

#include <cstdint>
#include <memory>

namespace rex::graphics::d3d12::gowj {

struct Denoiser;

// A point at view depth w through ndc (x, y) is eye + w * (x * ray_x + y * ray_y + ray_0).
struct DenoiseCamera {
  float eye[3], ray_x[3], ray_y[3], ray_0[3];
};

struct DenoiseFrame {
  DenoiseCamera now, before;
  float travel[3];         // from this frame's positions to the last one's
  bool forget;             // nothing of the last frame counts
  uint32_t slot;           // of the frames whose uploads may still be in use
  // All of them rest readable. Motion is where the surface was, minus where it is: on the picture (0 to 1) and in depth.
  ID3D12Resource *motion, *normal, *depth;
  ID3D12Resource *light, *way;  // light with the way it went, direction times brightness
  ID3D12Resource *smooth_light, *smooth_way;
};

std::shared_ptr<Denoiser> MakeDenoiser(ID3D12Device* device, uint32_t width, uint32_t height, uint32_t slots);
// Leaves its own descriptor heap and compute root signature set.
void Denoise(ID3D12GraphicsCommandList* list, Denoiser& denoiser, const DenoiseFrame& frame);

}  // namespace rex::graphics::d3d12::gowj
