#pragma once
// Exact motion vectors for things that move by themselves (characters, props, foliage in the wind).
//
// The camera's own motion is worked out from the depth buffer. For a draw whose constants changed since the
// last frame the game's vertex shader is run twice more with stream output, once with this frame's constants
// and once with the last frame's, and the two sets of positions are rasterised into the motion vector image.
#include <cstdint>
#include <cstddef>

#include <rex/ui/d3d12/d3d12_api.h>

namespace rex::graphics {
class RegisterFile;
}

namespace rex::graphics::d3d12 {
class D3D12CommandProcessor;

namespace gowj {

struct MotionDraw {
  const void* vs_binary = nullptr;  // DXBC with SV_Position among its outputs
  size_t vs_binary_size = 0;
  uint64_t vs_hash = 0;
  const uint64_t* float_bitmap = nullptr;  // four words: the constants the shader reads, in upload order
  ID3D12RootSignature* root_signature = nullptr;
  ID3D12PipelineState* pipeline = nullptr;  // restored afterwards
  uint32_t constants_parameter = 0;         // root parameter of the vertex float constants
  D3D12_GPU_VIRTUAL_ADDRESS constants = 0;  // what is bound there
  uint32_t vertex_count = 0;
  bool indexed = false;
  uint64_t geometry = 0;  // hash of the index and vertex buffer addresses
  uint32_t viewport[4] = {};
};

// Called right after a scene draw was recorded. Remembers its constants and, if they changed, records the
// two stream output passes: true, and the pipeline has to be bound again.
bool MotionNoteDraw(D3D12CommandProcessor& cp, const RegisterFile& regs, const MotionDraw& draw);
// Start of a new guest frame (after the swap).
void MotionBeginFrame();
// Drops what was recorded for a frame that is not upscaled.
void MotionDiscard(D3D12CommandProcessor& cp);
// Draws the moving things of the frame that just ended over the camera's motion vectors. mv: R16G16_FLOAT in
// the render target state, depth: the scene depth as a shader resource. Runs inside a command list callback.
struct MotionPass;
MotionPass* MotionPrepare(D3D12CommandProcessor& cp, ID3D12Resource* mv, ID3D12Resource* depth, uint32_t width,
                          uint32_t height, float jitter_x, float jitter_y);
void MotionRecord(ID3D12GraphicsCommandList* list, MotionPass* pass);
// The same for ray tracing, before the upscaler asks: what does not move by itself is kMotionNone. The picture rests readable.
constexpr float kMotionNone = 1e4f;
MotionPass* MotionPrepareEarly(D3D12CommandProcessor& cp, ID3D12Resource* mv, ID3D12Resource* depth, uint32_t width, uint32_t height, float jitter_x,
                               float jitter_y);
void MotionRecordEarly(ID3D12GraphicsCommandList* list, MotionPass* pass);

}  // namespace gowj
}  // namespace rex::graphics::d3d12
