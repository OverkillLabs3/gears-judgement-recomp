#pragma once
// Ray traced light on top of the game's own.
//
// The game's vertex shaders are run once more with stream output and a camera matrix that changes nothing, which gives
// the triangles of the scene relative to the camera. They become acceleration structures: one per mesh, kept while the
// mesh stands still. Where the game would lay its own ambient occlusion over the finished opaque picture, rays are
// traced from the depth buffer and the result goes there instead, before fog and transparent things.
#include <cstdint>

#include <rex/graphics/d3d12/gowj_motion.h>

namespace rex::graphics::d3d12::gowj {

struct RayDraw {
  MotionDraw draw;
  float ndc_scale[3] = {}, ndc_offset[3] = {};  // what the translated shader does to the position at its end
  bool front_clockwise = false, two_sided = false;
  uint32_t vertex_buffer = 0;  // its address
  bool sprites = false;        // four corners each, else triangles
  int coordinate = -1;         // which output of the vertex shader places the textures: number * 2, + 1 for its last half
  ID3D12Resource* textures[2] = {};
  bool holes = false;          // the first texture tells where the mesh has holes, in this channel
  uint32_t channel = 0;
  bool glass = false;          // or water: drawn after the rays, there for those of the next frame
  bool shiny = false;  // its material reads a picture of the surroundings
  bool skinned = false;                         // reads its constants through an address register
};

struct RayTarget {
  ID3D12Resource* color = nullptr;  // the picture the game is drawing, in the render target state
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// Whether rays are to be traced: switched on, and the card can.
bool RaysEnabled(D3D12CommandProcessor& cp);
// Called right after an opaque scene draw was recorded. True: the pipeline has to be bound again.
bool RaysNoteDraw(D3D12CommandProcessor& cp, const RegisterFile& regs, const RayDraw& ray);
// The game draws a thing into a shadow map, and later lays that shadow over the picture.
void RaysNoteCaster(uint32_t vertex_buffer);
// The game lays a shadow over the picture. True: it will be traced, and the draw is not needed.
bool RaysTakeShadow(D3D12CommandProcessor& cp, const RegisterFile& regs);
// Glass or water was drawn, and what it mirrors is not on it yet. Laying it over: true, and everything has to be bound
// again. last_chance: nothing transparent comes after this, so that panes the game left out this time are laid as well.
bool RaysPaneWaits(bool last_chance);
bool RaysLayPanes(D3D12CommandProcessor& cp, const RayTarget& target);
// Transparent things that may glow, drawn after the rays. True: the pipeline has to be bound again.
bool RaysNoteSparks(D3D12CommandProcessor& cp, const RegisterFile& regs, const RayDraw& ray);
// The finished picture in high dynamic range, before the last full-screen passes.
void RaysNoteFinished(ID3D12Resource* picture);
// The picture and its depth are ready and nothing transparent was drawn yet. True if rays were traced: everything the
// command list had bound has to be bound again.
bool RaysTrace(D3D12CommandProcessor& cp, const RayTarget& target, ID3D12Resource* depth, bool usual_place);
// Whether the last frames had no draw of the usual kind to do this at.
bool RaysMissedLastFrame();
// Whether this frame already had its rays.
bool RaysDone();
void RaysBeginFrame(D3D12CommandProcessor& cp);

}  // namespace rex::graphics::d3d12::gowj
