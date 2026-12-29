#pragma once
// Path tracing: the light of a level is worked out from its lamps instead of being laid over what the game draws.
//
// The game's surface shaders have a constant that lights a surface evenly, which the editor of its engine used to show a
// level without light. With that at one and every other light at zero, the opaque picture holds the colours of the
// surfaces and what glows by itself. A table tells which constants those are in each shader.
#include <cstdint>

#include <memory>
#include <vector>

#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/register_file.h>

namespace rex::graphics::d3d12::gowj {

// What stands in a part of a level and lights it, as src/gowj_level.h reads it.
struct LevelLamp {
  float place[3], radius;
  float direction[3], cos_outer;  // of a sky: the light from below
  float light[3], falloff;
  float cos_inner;
  uint32_t kind, flags;  // 0 point, 1 spot, 2 sun, 3 sky
  float bounce;          // how much of its light surfaces send on
};
static_assert(sizeof(LevelLamp) == 64);

struct LevelScenery {
  std::vector<float> corners;  // of triangles, three numbers each
  bool two_sided = false;
};
struct LevelPlaced {
  uint32_t scenery;
  float rows[3][4];  // from the thing to the world
};
struct PathChunk {
  std::vector<LevelLamp> lamps;
  std::vector<LevelScenery> scenery;
  std::vector<LevelPlaced> placed;
  bool first = false;  // of another level: what was there before goes
};
// May be called on any thread.
void PathAdd(std::unique_ptr<PathChunk> chunk);
// The next part for the renderer, without its lamps. Null: there is none.
std::unique_ptr<PathChunk> PathTakeChunk();
// What the shaders read: the lamps and which of them reach each part of the level. Null while nothing has changed.
struct PathLevel {
  std::vector<uint32_t> words;
  uint32_t lamps = 0;
};
std::unique_ptr<PathLevel> PathTakeLevel();

// Whether the draws of this frame lose their light, because it will be traced.
bool PathFrame();
void PathBeginFrame(bool ready);

// Takes the light out of one draw, and puts its constants back.
class WithoutLight {
 public:
  // vertex, pixel, textures: whether what is bound of each is current; white: the first of two textures that are to be white.
  WithoutLight(RegisterFile& regs, bool& vertex, bool& pixel, bool& textures, uint32_t& white)
      : regs_(regs), vertex_current_(vertex), pixel_current_(pixel), textures_current_(textures), white_(white) {}
  ~WithoutLight();
  // False: the draw only adds the light of a lamp.
  // dark: not even the light that shows the colours. later: neither, because another draw will show them.
  bool Apply(const Shader& vertex_shader, uint64_t pixel_shader, bool dark, bool later);
  // The light of this one is stored with its corners.
  bool lit_vertices() const { return lit_vertices_; }
  // Its material shines by itself and takes no light.
  bool unlit() const { return unlit_; }
  // Its shader has no even light to show the colour with: what it draws is only what it gives off itself.
  bool blank() const { return blank_; }
  // Its colour is shown by a lamp where the viewer is, so what leans away from there is darker.
  bool held_lamp() const { return held_lamp_; }
  // The light that comes from everywhere is part of its shader, and shows its colour.
  bool surrounded() const { return surrounded_; }
  // A thing that moves: what it gives off itself is worth a draw of its own.
  bool may_glow() const { return may_glow_; }

 private:
  void Set(uint32_t constant, float value, bool rgb_only);
  RegisterFile& regs_;
  bool& vertex_current_;
  bool& pixel_current_;
  bool& textures_current_;
  uint32_t& white_;
  struct Saved {
    uint32_t constant, words[4];
  } saved_[40];
  uint32_t count_ = 0;
  bool lit_vertices_ = false, unlit_ = false, blank_ = false, held_lamp_ = false, surrounded_ = false, may_glow_ = false;
};

// Lets one draw read white instead of the light stored with its corners.
class WhiteVertices {
 public:
  WhiteVertices(RegisterFile& regs, const std::vector<Shader::VertexBinding>& bindings, uint32_t address, uint32_t bytes, bool& current);
  ~WhiteVertices();

 private:
  RegisterFile& regs_;
  bool& current_;
  uint32_t at_ = 0, saved_[2] = {};
};

}  // namespace rex::graphics::d3d12::gowj
