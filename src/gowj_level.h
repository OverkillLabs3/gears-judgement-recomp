// gowj - reads what path tracing needs out of the package of a level: all its lamps, of which the game itself only needs a
// few because the light of the others is in its lightmaps, and everything that stands in it, of which the game only draws
// what is in sight.
#pragma once

#include <cstdint>
#include <vector>

#include "gowj_packages.h"

namespace rex::glue {

// The last one is what surrounds a level: light is the sky, direction the sky around the sun, falloff how far below the
// horizon it still shines, in degrees, cos_inner how much more light surfaces send on than they show.
enum LampKind : uint32_t { kPointLamp, kSpotLamp, kSunLamp, kSkyLamp, kSurroundings };
enum LampFlags : uint32_t {
  kLampNotPeople = 1,    // does not light what moves
  kLampNoShadow = 2,
  kLampOff = 4,          // at the start of the level
  kLampNotRooms = 8,     // does not light what stands still
  kLampBaked = 16,       // its light is in the lightmaps
};

struct Lamp {
  float place[3], radius;
  float direction[3], cos_outer;
  float light[3], falloff;  // linear, times the brightness
  float cos_inner;
  LampKind kind;
  uint32_t flags;
  float bounce;  // how much of its light surfaces send on
};
static_assert(sizeof(Lamp) == 64);

struct Scenery {
  std::vector<float> corners;  // of triangles, three numbers each
  bool two_sided = false;
};
struct Placed {
  uint32_t scenery;
  float rows[3][4];  // from the thing to the world
};
struct Level {
  std::vector<Lamp> lamps;
  std::vector<Scenery> scenery;
  std::vector<Placed> placed;
};

// Adds what is in an unpacked package.
void ReadLevel(const Bytes& package, Level* level);

}  // namespace rex::glue
