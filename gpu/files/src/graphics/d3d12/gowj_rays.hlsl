// The ray tracing passes. Compiled by scripts/build-ray-shaders.ps1 into gowj_rays_shaders.h.
//
// Positions are relative to the camera. The light of the game is baked, so the rays do not replace it: what stands close
// to a surface takes away the share of the baked light that should not have arrived there, and the light that everything
// in sight of it sends back is added.

struct Camera {
  // A point at view depth w through ndc (x, y) is eye + w * (x * ray_x + y * ray_y + ray_0).
  float3 eye;
  float depth_a;  // view depth = depth_b / (depth - depth_a)
  float3 ray_x;
  float depth_b;
  float3 ray_y;
  float pad0;
  float3 ray_0;
  float pad1;
  float4 clip_x, clip_y, clip_w;  // and the way back
};

// A thing that casts a shadow, as the game describes it.
struct Shadow {
  float3 light;   // where the light comes from: a place, or a direction
  float is_place;
  float3 middle;  // the light fades with the distance from here
  float size;     // one over how far it reaches
  float dark;     // what is left in the shadow
  uint casters;   // instance mask
  uint2 pad;
};

cbuffer Frame : register(b0) {
  Camera now, before;
  float3 travel;  // from this frame's positions to the last one's
  uint frame;
  float3 origin;  // position in the world = position - origin
  uint view;
  uint2 size;       // of the picture
  uint2 ray_size;   // of what is traced
  float reach;      // how far a thing takes light away
  float occlusion_strength, bounce_strength;
  uint has_past;
  float mirror_strength;
  float shadow_strength, glow_strength;
  uint shadow_count;
  uint spark_count;   // corners of glowing sprites of the last frame, four for each
  uint path;          // whether all light is traced: then the picture only has the colours of the surfaces
  uint cell;          // pixels of the picture, each way, for one that is traced
  uint world;         // changes when everything that was remembered is worthless
  uint glow_count;    // corners of glowing triangles, behind the sprites
  uint samples;       // rays for each traced pixel
  uint glass_count;   // meshes of glass and water in sight
  float seconds;
  uint smoothed;      // whether the denoiser smooths the light of path tracing: then straight and bounced light are one, see hand_over
  float2 shaken;      // how the shift of the picture for smooth edges changed since the last frame, on the picture (0 to 1)
  uint moves;         // whether it is known how things move
  Shadow shadows[16];
};
cbuffer Pass : register(b1) { uint step_size; };
cbuffer Drawn : register(b2) { uint4 drawn[2]; };  // a bit for each pane that the game just drew

struct Instance {
  uint first;     // of its corners, in words
  uint kind;      // the bits below
  uint textures;  // two of its material, sixteen bits each; 0: none
  uint channel;   // of the first texture, that holds the holes
};
static const uint kMoving = 1, kShiny = 2, kKnown = 4, kTextured = 8, kHoles = 16, kUnlit = 64, kTwoSided = 128,
                  kFromFile = 256, kPerson = 512, kBlank = 1024, kHeldLamp = 2048;  // stands in the level, but the game has not drawn it yet
static const uint kSolid = 0x7F, kGlass = 0x80, kDrawn = 3, kInstances = 16384;  // instance masks

RaytracingAccelerationStructure scene : register(t0);
ByteAddressBuffer positions : register(t1);
StructuredBuffer<Instance> instances : register(t2);
Texture2D<float> depth_buffer : register(t3);
Texture2D<float4> picture : register(t4);
Texture2D<float4> guide : register(t5);       // normal and view depth, half size
Texture2D<float4> past_guide : register(t6);
Texture2D<float3> lit : register(t7);         // the picture at a quarter of its size
Texture2D<float4> light : register(t8);       // bounced light, share of the baked light that arrives
Texture2D<float4> past_light : register(t9);
Texture2D<float2> about : register(t10);      // brightness of the picture around, frames gathered
Texture2D<float2> past_about : register(t11);
Texture2D<float4> mirrored : register(t12);     // light from the mirrored direction, how far away it left
Texture2D<float2> gloss : register(t13);        // how much of it is seen
Texture2D<float4> direct_light : register(t14); // light of glowing things, share of the light left in shadows
Texture2D<float4> material : register(t15);     // normal with the bumps of the material, kind of the instance
Texture2D<float4> finished : register(t16);     // the last picture with everything transparent in it

RWByteAddressBuffer tally : register(u0);
RWByteAddressBuffer memory : register(u1);    // light seen earlier, by place
RWTexture2D<float4> output : register(u2);
RWTexture2D<float2> output2 : register(u3);
RWTexture2D<float4> output4 : register(u3, space1);
RWTexture2D<float4> output5 : register(u5);
ByteAddressBuffer sparks : register(t0, space2);      // corners of glowing sprites
Texture2D<float3> after : register(t17);        // like lit, but of the last frame and with everything that was traced
Texture2D<float4> panes : register(t18);        // light that glass and water mirror, how much of it is seen
Texture2D<float4> bent : register(t19);         // where the light through them comes from, on the screen, and their number
Texture2D<float4> apart : register(t20);        // what moving things give off by themselves
Texture2D<float4> textures[] : register(t0, space1);
ByteAddressBuffer level : register(t1, space2);  // the lamps of the level, see Arrange in gowj_path.cpp
ByteAddressBuffer level_corners : register(t2, space2);
ByteAddressBuffer level_placed : register(t3, space2);  // the turn and size of each thing
RWByteAddressBuffer lamps : register(u4);      // what shines: count, then place, size and light of each

SamplerState smooth_clamp : register(s0);
SamplerState tiled : register(s1);

#define ROOT                                                                                       \
  "CBV(b0), SRV(t0), SRV(t1), SRV(t2), UAV(u0), UAV(u1), RootConstants(num32BitConstants = 1, b1), " \
  "DescriptorTable(SRV(t3, numDescriptors = 18), UAV(u2, numDescriptors = 2), UAV(u3, space = 1, offset = 19), UAV(u5, offset = 20)), SRV(t0, space = 2), UAV(u4), " \
  "DescriptorTable(SRV(t0, space = 1, numDescriptors = 4096, flags = DESCRIPTORS_VOLATILE)), CBV(b2), SRV(t1, space = 2), SRV(t2, space = 2), SRV(t3, space = 2), " \
  "StaticSampler(s0, filter = FILTER_MIN_MAG_LINEAR_MIP_POINT, addressU = TEXTURE_ADDRESS_CLAMP, addressV = TEXTURE_ADDRESS_CLAMP), " \
  "StaticSampler(s1, filter = FILTER_MIN_MAG_MIP_LINEAR)"

static const uint kPlaces = 1 << 19;

bool IsSky(float d) { return d - now.depth_a < now.depth_b * 1e-6; }
float ViewDepth(float d) { return now.depth_b / (d - now.depth_a); }
float2 Ndc(float2 pixel, float2 of) { return float2(pixel.x / of.x * 2.0 - 1.0, 1.0 - pixel.y / of.y * 2.0); }
float3 Direction(Camera c, float2 ndc) { return ndc.x * c.ray_x + ndc.y * c.ray_y + c.ray_0; }
float3 Position(float2 pixel, float w) { return now.eye + w * Direction(now, Ndc(pixel, size)); }
// The pixel that is traced for a cell. Where its pixels are on different things, every second cell takes the nearest and the
// others the farthest one: so a chain and the wall behind it both have cells of their own.
uint2 PixelOf(uint2 id) {
  const uint2 first = min(id * cell, size - 1), last = min(first + cell - 1, size - 1);
  const uint2 at[4] = {first, uint2(last.x, first.y), uint2(first.x, last.y), last};
  float w[4], low = 1e9, high = 0;
  [unroll] for (uint i = 0; i < 4; ++i) {
    const float d = depth_buffer[at[i]];
    w[i] = IsSky(d) ? 1e9 : ViewDepth(d);
    low = min(low, w[i]);
    if (w[i] < 1e9) high = max(high, w[i]);
  }
  if (low == 1e9 || (high < low * 1.02 + 1.0 && w[0] < 1e9)) return first;
  const float wanted = (id.x + id.y) & 1 ? high : low;
  [unroll] for (uint k = 0; k < 4; ++k)
    if (w[k] == wanted) return at[k];
  return first;
}
float Brightness(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// Where a position is on the screen: uv and view depth.
float3 Project(Camera c, float3 p) {
  const float w = dot(c.clip_w, float4(p, 1));
  const float2 ndc = float2(dot(c.clip_x, float4(p, 1)), dot(c.clip_y, float4(p, 1))) / max(w, 1e-3);
  return float3(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5, w);
}

uint Mix(uint x) {
  x = x * 747796405u + 2891336453u;
  x = ((x >> ((x >> 28) + 4)) ^ x) * 277803737u;
  return (x >> 22) ^ x;
}
float Random(inout uint seed) {
  seed = Mix(seed);
  return float(seed >> 8) * (1.0 / 16777216.0);
}

float3 AroundNormal(float3 n, float2 r) {
  const float a = 6.2831853 * r.x, z = 1.0 - 2.0 * r.y, s = sqrt(saturate(1.0 - z * z));
  return normalize(n * 1.0001 + float3(cos(a) * s, sin(a) * s, z));
}

uint PackLight(float3 c) {
  const float m = max(max(c.r, c.g), max(c.b, 1e-6));
  const int e = clamp(int(ceil(log2(m))) + 15, 0, 31);
  const uint3 v = min(uint3(round(c * exp2(15 - e) * 511.0)), 511);
  return v.r | v.g << 9 | v.b << 18 | uint(e) << 27;
}
float3 UnpackLight(uint p) { return float3(p & 511, p >> 9 & 511, p >> 18 & 511) / 511.0 * exp2(int(p >> 27) - 15); }

// Light is remembered in boxes of the world, one for each of the six directions a surface can roughly face.
uint2 Place(float3 p, float3 n) {
  const int3 box = int3(floor((p - origin) / 40.0));
  const float3 a = abs(n);
  const uint side = a.x > a.y && a.x > a.z ? (n.x > 0 ? 0 : 1) : a.y > a.z ? (n.y > 0 ? 2 : 3) : (n.z > 0 ? 4 : 5);
  const uint h = Mix(world + uint(box.x) + Mix(uint(box.y) + Mix(uint(box.z) + side * 7919u)));
  return uint2((h & (kPlaces - 1)) * 8, Mix(h ^ uint(box.x) * 73856093u ^ uint(box.y) * 19349663u ^ uint(box.z) * 83492791u) | 1);
}

struct Triangle {
  float3 a, b, c;
  float2 ta, tb, tc;
};
Triangle Corners(Instance i, uint primitive) {
  const uint step = i.kind & kTextured ? 20 : 12, at = i.first * 4 + primitive * 3 * step;
  Triangle t = (Triangle)0;
  if (i.kind & kFromFile) {
    const float3x3 turn = float3x3(asfloat(level_placed.Load3(i.channel * 48)), asfloat(level_placed.Load3(i.channel * 48 + 16)), asfloat(level_placed.Load3(i.channel * 48 + 32)));
    t.a = mul(turn, asfloat(level_corners.Load3(at)));
    t.b = mul(turn, asfloat(level_corners.Load3(at + 12)));
    t.c = mul(turn, asfloat(level_corners.Load3(at + 24)));
    return t;
  }
  t.a = asfloat(positions.Load3(at));
  t.b = asfloat(positions.Load3(at + step));
  t.c = asfloat(positions.Load3(at + step * 2));
  if (i.kind & kTextured) {
    t.ta = asfloat(positions.Load2(at + 12));
    t.tb = asfloat(positions.Load2(at + step + 12));
    t.tc = asfloat(positions.Load2(at + step * 2 + 12));
  }
  return t;
}
float2 Coordinate(Triangle t, float2 b) { return t.ta + b.x * (t.tb - t.ta) + b.y * (t.tc - t.ta); }
float4 Texel(uint which, float2 uv, float level) { return textures[NonUniformResourceIndex(which)].SampleLevel(tiled, uv, level); }
// A picture of bumps is blue all over, a rough one less so.
bool IsBumps(float3 mean) {
  const float most = max(mean.r, mean.g);
  return (mean.b > 0.65 && all(abs(mean.rg - 0.5) < 0.2) && mean.b > mean.r + 0.1) || (mean.b > 0.45 && mean.b > most * 1.3 && min(mean.r, mean.g) > 0.15);
}

// Whether a mesh with holes is there at this point.
bool IsSolid(uint instance, uint primitive, float2 barycentrics) {
  const Instance i = instances[instance];
  if (!(i.kind & kHoles) || !(i.textures & 0xFFFF)) return true;
  return Texel(i.textures & 0xFFFF, Coordinate(Corners(i, primitive), barycentrics), 1.0)[i.channel & 3] > 0.333;
}
#define FOLLOW(q)                                                                                               \
  while (q.Proceed())                                                                                           \
    if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&                                                   \
        IsSolid(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))       \
      q.CommitNonOpaqueTriangleHit();

struct Hit {
  float3 p, n;     // place, normal
  float3 pattern;  // of its texture, one on average
  float3 colour;   // of its texture
  uint kind;
};
Hit Found(uint instance, uint primitive, float2 barycentrics, float3 from, float3 direction, float t) {
  const Instance i = instances[instance];
  const Triangle c = Corners(i, primitive);
  Hit h;
  h.p = from + t * direction;
  h.kind = i.kind;
  const float3 across = cross(c.b - c.a, c.c - c.a);
  h.n = dot(across, across) > 1e-12 ? normalize(across) : -normalize(direction);
  if (dot(h.n, direction) > 0) h.n = -h.n;
  h.pattern = 1.0;
  h.colour = 0.3;
  if (i.kind & kTextured) {
    const float2 uv = Coordinate(c, barycentrics), u = c.tb - c.ta, v = c.tc - c.ta;
    const float spread = sqrt(abs(u.x * v.y - u.y * v.x) / max(length(across), 1e-4));  // of the texture over the surface
    [unroll] for (uint k = 0; k < 2; ++k) {
      const uint which = k ? i.textures >> 16 : i.textures & 0xFFFF;
      if (!which) continue;
      const float3 mean = Texel(which, uv, 12.0).rgb;
      if (IsBumps(mean)) continue;
      float2 texels;
      textures[NonUniformResourceIndex(which)].GetDimensions(texels.x, texels.y);
      const float3 here = Texel(which, uv, max(log2(spread * texels.x * t * 0.004 + 1.0), 0.0)).rgb;
      h.pattern = clamp(here / max(mean, 0.03), 0.1, 3.0);
      h.colour = min(here * here, 0.75);
      break;
    }
  }
  return h;
}

// The normal of a surface with the bumps of its material, as fine as so many pixels can show them.
float3 Bumpy(Instance i, uint primitive, float2 barycentrics, float3 n, float w, float pixels) {
  if (!(i.kind & kTextured)) return n;
  const Triangle c = Corners(i, primitive);
  const float2 uv = Coordinate(c, barycentrics), u = c.tb - c.ta, v = c.tc - c.ta;
  const float det = u.x * v.y - u.y * v.x;
  if (abs(det) < 1e-12) return n;
  const float3 e1 = c.b - c.a, e2 = c.c - c.a;
  [unroll] for (uint k = 0; k < 2; ++k) {
    const uint which = k ? i.textures >> 16 : i.textures & 0xFFFF;
    if (!which || !IsBumps(Texel(which, uv, 12.0).rgb)) continue;
    float2 texels;
    textures[NonUniformResourceIndex(which)].GetDimensions(texels.x, texels.y);
    const float spread = sqrt(abs(det) / max(length(cross(e1, e2)), 1e-4));
    const float2 bump = Texel(which, uv, max(log2(spread * texels.x * w * 2.0 * pixels / size.x + 1e-3), 0.0)).rg * 2.0 - 1.0;
    const float3 along_u = normalize((e1 * v.y - e2 * u.y) / det), along_v = normalize((e2 * u.x - e1 * v.x) / det);
    const float3 out_n = normalize(n * sqrt(saturate(1.0 - dot(bump, bump))) + along_u * bump.x + along_v * bump.y);
    return dot(out_n, n) > 0.2 ? out_n : n;
  }
  return n;
}

// ---- Path tracing: light from the lamps of the level ----

struct LevelLamp {
  float3 place;
  float radius;
  float3 direction;
  float cos_outer;
  float3 light;
  float falloff;
  float cos_inner;
  uint kind, flags;  // 0 point, 1 spot, 2 sun, 3 sky
  float bounce;      // how much of its light surfaces send on: the makers of a level chose it for each lamp
};
static const float kBrightest = 50.0;  // surfaces are painted brighter than white, and the lamps are weak in turn
static const float kPainted = 6.8;     // how much brighter the shaders of characters draw their colours than the textures are, measured
static const uint kNotPeople = 1, kNoShadow = 2, kNotRooms = 8;
static const float kEven = 1.0 / 1024.0;  // the light the colours of the surfaces were drawn with

LevelLamp Lamp(uint i) {
  const uint at = (level.Load(8) + i * 16) * 4;
  LevelLamp l;
  const float4 a = asfloat(level.Load4(at)), b = asfloat(level.Load4(at + 16)), c = asfloat(level.Load4(at + 32));
  const uint4 d = level.Load4(at + 48);
  l.place = a.xyz;
  l.radius = a.w;
  l.direction = b.xyz;
  l.cos_outer = b.w;
  l.light = c.rgb;
  l.falloff = c.a;
  l.cos_inner = asfloat(d.x);
  l.kind = d.y;
  l.flags = d.z;
  l.bounce = asfloat(d.w);
  return l;
}

// The lamps that reach a place of the world: where their list starts, and how many.
uint2 LampsNear(float3 world_place) {
  const int3 c = int3(floor(world_place / 384.0));
  const uint size = level.Load(0);
  if (!size) return 0;
  const uint h = Mix(uint(c.x) + Mix(uint(c.y) + Mix(uint(c.z))));
  const uint key = Mix(h ^ uint(c.x) * 73856093u ^ uint(c.y) * 19349663u ^ uint(c.z) * 83492791u) | 1;
  for (uint i = 0; i < 16; ++i) {
    const uint4 e = level.Load4(32 + ((h + i) & (size - 1)) * 16);
    if (!e.w) return 0;
    if (e.x == key) return e.yz;
  }
  return 0;
}

// What a lamp gives to a surface, the way the engine of the game fades it. Walls in between are not looked at.
float3 LampOn(LevelLamp l, float3 world_place, float3 n, bool moving, out float3 to) {
  to = l.place - world_place;
  const float d2 = dot(to, to), left = 1.0 - d2 / (l.radius * l.radius);
  if (left <= 0.0 || l.flags & (moving ? kNotPeople : kNotRooms)) return 0;
  const float3 direction = to / sqrt(max(d2, 1e-3));
  float share = pow(left, l.falloff) * saturate(dot(direction, n));
  if (l.kind == 1) {
    const float cone = saturate((dot(-direction, l.direction) - l.cos_outer) / (l.cos_inner - l.cos_outer));
    share *= cone * cone;
  }
  return l.light * share;
}

// A ray with a number in it that is none can stop the whole card. Comparisons with such a number are false.
bool IsRay(float3 from, float3 direction, float far) { return dot(from, from) < 1e14 && dot(direction, direction) > 0.25 && dot(direction, direction) < 4.0 && far >= 0.0 && far <= 1e6; }

bool Reaches(float3 from, float3 direction, float far) {
  if (!IsRay(from, direction, far)) return false;
  RayDesc r;
  r.Origin = from;
  r.Direction = direction;
  r.TMin = 0.0;
  r.TMax = far;
  RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
  q.TraceRayInline(scene, 0, kSolid, r);
  FOLLOW(q)
  return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

// All light that comes straight from the lamps and the sun to a surface, and the part of it that goes on from there.
// way: the directions it comes from, each as long as its light is bright, and how bright it would be if all of it came
// from straight above.
float3 FromLamps(float3 p, float3 n, float off, bool moving, inout uint seed, out float3 goes_on, inout float4 way) {
  goes_on = 0;
  const float3 from = p + n * off, w = p - origin;
  float3 sum = 0;
  const uint suns = min(level.Load(12), 4);
  for (uint s = 0; s < suns; ++s) {
    const LevelLamp l = Lamp(s);
    const float facing = dot(n, -l.direction);
    if (facing <= 0.0 || l.flags & (moving ? kNotPeople : kNotRooms)) continue;
    const float3 to = normalize(-l.direction + AroundNormal(-l.direction, float2(Random(seed), Random(seed))) * 0.01);
    if (!Reaches(from, to, 1e5)) continue;
    sum += l.light * facing;
    goes_on += l.light * facing * l.bounce;
    way += float4(-l.direction * facing, 1.0) * Brightness(l.light);
  }
  // One of the lamps in reach, chosen by what it would give. So only walls in between make noise.
  const uint2 list = LampsNear(w);
  float all = 0, chosen_share = 0;
  uint chosen = 0;
  float3 light_there = 0, to = 0;
  for (uint i = 0; i < list.y; ++i) {
    const uint which = level.Load((level.Load(4) + list.x + i) * 4);
    float3 towards;
    const LevelLamp l = Lamp(which);
    const float3 gives = LampOn(l, w, n, moving, towards);
    const float share = Brightness(gives);
    if (share <= 0.0) continue;
    all += share;
    if (Random(seed) * all < share) {
      chosen = which;
      chosen_share = share;
      light_there = gives;
      to = towards;
    }
  }
  if (chosen_share > 0) {
    const LevelLamp l = Lamp(chosen);
    const float3 there = normalize(to);
    // Lamps have a size: their shadows get softer with the distance.
    to += (AroundNormal(float3(0, 0, 0.001), float2(Random(seed), Random(seed)))) * min(l.radius * 0.02, 12.0) - n * off;
    const float far = length(to);
    if (l.flags & kNoShadow || Reaches(from, to / far, max(far - 14.0, 0.0))) {
      sum += light_there * (all / chosen_share);
      goes_on += light_there * (all / chosen_share) * l.bounce;
      way += float4(there, 1.0 / max(dot(there, n), 0.1)) * all;
    }
  }
  return sum;
}

// Where the sky has been seen: a share for each direction, one more than that is kept. Zero: never looked there. The game
// only draws what is in sight, so a ray that meets nothing may have missed a wall that was not drawn so far.
static const uint kOpenAt = 16 + 2048 * 32, kAround = 32, kUp = 16;
float3 OpenDirection(uint2 c) {
  const float a = (c.x + 0.5) / kAround * 6.2831853, z = (c.y + 0.5) / kUp * 1.2 - 0.2, s = sqrt(saturate(1.0 - z * z));
  return float3(cos(a) * s, sin(a) * s, z);
}
float Open(float3 d) {
  if (d.z <= -0.2) return 0;
  if (path == 2) return 1;  // with the complete level, what meets nothing is outside
  const uint2 c = min(uint2(frac(atan2(d.y, d.x) / 6.2831853 + 1.0) * kAround, (d.z + 0.2) / 1.2 * kUp), uint2(kAround, kUp) - 1);
  const float known = asfloat(lamps.Load(kOpenAt + 16 + (c.y * kAround + c.x) * 4));
  return known > 0 ? known - 1.0 : asfloat(lamps.Load(kOpenAt));
}
[RootSignature(ROOT)]
[numthreads(1, 1, 1)]
void find_sky() {
  float sum = 0, count = 0;
  for (uint i = 0; i < kAround * kUp; ++i) {
    const uint2 c = uint2(i % kAround, i / kAround);
    const uint at = kOpenAt + 16 + i * 4;
    float known = asfloat(lamps.Load(at));
    if (step_size) known = 0;  // another place
    const float3 on = Project(now, now.eye + OpenDirection(c) * 1e5);
    if (on.z > 0 && all(on.xy > 0.0) && all(on.xy < 1.0)) {
      const float d = depth_buffer[uint2(on.xy * size)];
      const float open = IsSky(d) || ViewDepth(d) > 9000.0;
      known = known > 0 ? lerp(known, 1.0 + open, 0.1) : 1.0 + open;
    }
    lamps.Store(at, asuint(known));
    if (known > 0 && c.y > 2) {
      sum += known - 1.0;
      ++count;
    }
  }
  // Where nobody has looked it is as elsewhere, and rather closed than open.
  const float mean = count > 0 ? sum / count : 0.0;
  lamps.Store(kOpenAt, asuint(mean * mean));
}

// The light from outside of the level, as it was when its lightmaps were made.
float3 SkyLight(float3 direction) {
  const float open = Open(direction);
  if (open <= 0.0) return 0;
  const LevelLamp a = Lamp(level.Load(24));
  float3 light = a.light;
  if (level.Load(12)) {
    const float near = saturate(dot(direction, -Lamp(0).direction));
    light = lerp(light, a.direction, near * near);
  }
  return light * open * saturate(1.0 + direction.z / max(sin(radians(a.falloff)), 0.02));
}
// How much more light surfaces send on than they show.
float Boost() { return asfloat(level.Load((level.Load(8) + level.Load(24) * 16 + 12) * 4)); }

// The picture of the last frame with its traced light, where it shows this place.
bool SeenLast(Hit h, out float3 colour) {
  colour = 0;
  if (!has_past) return false;
  const float3 was = Project(before, h.p + travel);
  if (was.z < 1.0 || any(was.xy < 0.0) || any(was.xy > 1.0)) return false;
  const float4 seen = past_guide[uint2(was.xy * size / cell)];
  if (seen.w <= 0 || abs(seen.w - was.z) > (h.kind & kMoving ? 50.0 : 0.01 * was.z + 1.0) || dot(seen.xyz, h.n) < 0.2) return false;
  colour = lit.SampleLevel(smooth_clamp, was.xy, 0);  // see send_on
  return true;
}

// The light that a place sent on when it was last seen. It does not depend on where the camera looks now.
bool Kept(Hit h, inout uint seed, out float3 colour) {
  colour = 0;
  if (h.kind & kMoving) return false;
  // From one of the boxes around it, so that they blend into each other.
  const float3 near = (float3(Random(seed), Random(seed), Random(seed)) - 0.5) * 36.0;
  const uint2 place = Place(h.p + near - h.n * dot(near, h.n), h.n), known = memory.Load2(place.x);
  if (known.x != place.y) return false;
  colour = UnpackLight(known.y);
  return true;
}

// The light that leaves a surface towards the viewer: from the picture where it can be seen, else as it was seen last.
bool LightAt(Hit h, inout uint seed, out float3 colour) {
  if (path) {
    float3 unused;
    float4 no_way = 0;
    if (!SeenLast(h, colour) && !Kept(h, seed, colour)) colour = h.colour * FromLamps(h.p, h.n, 0.5, h.kind & kPerson, seed, unused, no_way);
    return true;
  }
  const float3 p = h.p, n = h.n;
  const bool moving = h.kind & kMoving;
  const float3 at = Project(now, p);
  if (at.z > 1.0 && all(at.xy > 0.0) && all(at.xy < 1.0)) {
    const float d = depth_buffer[uint2(at.xy * size)];
    if (!IsSky(d) && abs(ViewDepth(d) - at.z) < (moving ? 50.0 : 0.01 * at.z + 1.0)) {
      colour = lit.SampleLevel(smooth_clamp, at.xy, 0);
      // What rays brought here in the last frame goes on from here: that makes it as many bounces as it takes.
      const float3 was = Project(before, p + travel);
      if (has_past && was.z > 1.0 && all(was.xy > 0.0) && all(was.xy < 1.0)) {
        const float seen = past_guide[uint2(was.xy * size / cell)].w;
        if (abs(seen - was.z) < (moving ? 50.0 : 0.02 * was.z + 1.0)) colour += max(after.SampleLevel(smooth_clamp, was.xy, 0) - colour, 0.0) * 0.4;
      }
      return true;
    }
  }
  // From one of the boxes around it, so that they blend into each other.
  const float3 near = (float3(Random(seed), Random(seed), Random(seed)) - 0.5) * 36.0;
  const uint2 place = Place(p + near - n * dot(near, n), n);
  const uint2 known = memory.Load2(place.x);
  colour = UnpackLight(known.y) * h.pattern;
  return known.x == place.y;
}

// Looks along every eighth pixel for meshes that are in the way of what the picture shows: they are gone from the game.
// The same rays tell how much of a mesh with holes is solid.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void verify(uint3 id : SV_DispatchThreadID) {
  const uint2 grid = view ? 2 : 8;
  if (any(id.xy >= (size + grid - 1) / grid)) return;
  const uint2 at = min(id.xy * grid + (view ? 0 : uint2(frame, frame / 8) * 5 % 8), size - 1);
  const float d = depth_buffer[at];
  const float seen = IsSky(d) ? 1e6 : ViewDepth(d);
  RayDesc r;
  r.Origin = now.eye;
  r.Direction = Direction(now, Ndc(at + 0.5, size));
  r.TMin = 0.0;
  r.TMax = 1e6;
  RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
  q.TraceRayInline(scene, 0, kSolid, r);
  FOLLOW(q)
  uint unused;
  const bool hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
  const float off = hit ? (q.CommittedRayT() - seen) / seen : 1.0;
  tally.InterlockedAdd(0, 1, unused);
  tally.InterlockedAdd(IsSky(d) ? 4 : !hit ? 8 : abs(off) < 0.001 ? 12 : abs(off) < 0.005 ? 16 : abs(off) < 0.02 ? 20 : off < 0 ? 24 : 28, 1, unused);
  if (hit && off < 0.01) tally.InterlockedAdd(64 + (q.CommittedInstanceID() & (kInstances - 1)) * 8 + (off < -0.01 ? 4 : 0), 1, unused);
  if (!view) return;
  const float shade = 0.3 + 0.7 * frac(q.CommittedInstanceID() * 0.618034);
  output[id.xy] = !hit ? float4(1, 0, 1, 1) : view == 2 ? float4(shade, frac(q.CommittedInstanceID() * 0.381966), instances[q.CommittedInstanceID()].kind, 1)
                : IsSky(d) ? float4(0, 0, 0.3, 1) : abs(off) < 0.005 ? float4(0, shade * 0.5, 0, 1) : off < 0 ? float4(1, 0, 0, 1) : float4(1, 0.7, 0, 1);
}

[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void shrink(uint3 id : SV_DispatchThreadID) {
  float2 whole;  // the game's target is taller than its picture
  picture.GetDimensions(whole.x, whole.y);
  const float2 texel = 1.0 / whole, at = min(id.xy * 4 + 1.0, size - 3.0) * texel;
  float3 sum = 0;
  float weight = 0;
  [unroll] for (uint i = 0; i < 4; ++i) {
    const float3 c = picture.SampleLevel(smooth_clamp, at + float2(i & 1, i >> 1) * 2.0 * texel, 0).rgb;
    const float w = 1.0 / (1.0 + Brightness(c));  // one bright spark must not light a room
    sum += c * w;
    weight += w;
  }
  output[id.xy] = float4(sum / weight, 1);
}

// The normal and depth of each traced pixel, and which mesh and material is there.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void surface(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const int2 at = PixelOf(id.xy);
  const float d = depth_buffer[at];
  output[id.xy] = 0;
  output4[id.xy] = 0;
  if (IsSky(d)) return;
  const float w = ViewDepth(d);
  RayDesc r;
  r.Origin = now.eye;
  r.Direction = Direction(now, Ndc(at + 0.5, size));
  r.TMin = w * 0.99 - 1.0;
  r.TMax = w * 1.01 + 1.0;
  RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
  q.TraceRayInline(scene, 0, path ? kDrawn : kSolid, r);
  FOLLOW(q)
  const float3 p = Position(at + 0.5, w);
  if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
    const Instance i = instances[q.CommittedInstanceID()];
    const Triangle t = Corners(i, q.CommittedPrimitiveIndex());
    const float3 across = cross(t.b - t.a, t.c - t.a);
    float3 n = dot(across, across) > 1e-12 ? normalize(across) : -normalize(r.Direction);
    if (dot(n, r.Direction) > 0) n = -n;
    uint unused;
    if (path && any(apart[at].rgb > 1e-4)) tally.InterlockedOr(64 + (q.CommittedInstanceID() & (kInstances - 1)) * 8 + 4, 0x80000000, unused);
    output[id.xy] = float4(n, w);
    output4[id.xy] = float4(Bumpy(i, q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), n, w, cell), kKnown | i.kind);
    return;
  }
  // From the depth buffer: of the two neighbours on each side the one on the same surface counts.
  float3 side[2];
  [unroll] for (uint axis = 0; axis < 2; ++axis) {
    const int2 s = axis ? int2(0, 1) : int2(1, 0);
    const int2 a = max(at - s, 0), b = min(at + s, int2(size) - 1);
    const float wa = ViewDepth(depth_buffer[a]), wb = ViewDepth(depth_buffer[b]);
    side[axis] = abs(wa - w) < abs(wb - w) ? p - Position(a + 0.5, wa) : Position(b + 0.5, wb) - p;
  }
  float3 n = normalize(cross(side[0], side[1]));
  if (dot(n, p - now.eye) > 0) n = -n;
  output[id.xy] = float4(n, w);
  output4[id.xy] = float4(n, 0);
}

// The game keeps the picture as three small floats of ten bits: three for the exponent, seven behind the point.
float3 Raw(float2 uv) {
  const uint3 bits = uint3(round(finished[uint2(uv * size)].rgb * 1023.0));
  const uint3 e = bits >> 7, m = bits & 127;
  return select(e == 0, m / 512.0, (1.0 + m / 128.0) * exp2(float3(e) - 3.0));
}
float3 Finished(float2 uv) { return Raw(uv) * asfloat(lamps.Load(4)); }

// How bright that picture is stored differs from level to level, by powers of two. What has nothing transparent in front of
// it looks the same in the picture with the traced light: most of the places looked at agree on the factor.
[RootSignature(ROOT)]
[numthreads(1, 1, 1)]
void find_scale() {
  uint votes[20] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, best = 0, all = 0;
  const float last = asfloat(lamps.Load(4));
  for (uint i = 0; i < 256; ++i) {
    const float2 uv = (float2(i % 16, i / 16) + 0.5) / 16.0;
    const float a = Brightness(after.SampleLevel(smooth_clamp, uv, 0)), b = Brightness(Raw(uv));
    if (a < 0.002 || b < 0.002) continue;
    ++votes[uint(clamp(round(log2(a / b)) + 10.0, 0.0, 19.0))];
    ++all;
  }
  for (uint k = 1; k < 20; ++k)
    if (votes[k] > votes[best]) best = k;
  const float now_scale = exp2(float(best) - 10.0);
  lamps.Store(4, asuint(all > 40 && votes[best] * 3 > all ? now_scale : last > 0 ? last : 0.0625));
}

// What a ray sees that leaves the level: the sky of the last frame, where the screen shows it in about that direction.
bool Sky(float3 direction, out float3 colour) {
  colour = 0;
  if (!has_past) return false;
  const float3 at = Project(before, now.eye + travel + normalize(direction) * 1e5);
  if (at.z <= 0) return false;
  const float2 aside = clamp(at.xy, 0.02, 0.98);
  const float2 places[3] = {aside, float2(aside.x, 0.1), float2(0.5, 0.03)};
  [unroll] for (uint i = 0; i < 3; ++i) {
    const float d = depth_buffer[uint2(places[i] * size)];
    if (IsSky(d) || ViewDepth(d) > 2500.0) {
      colour = min(Finished(places[i]), 4.0);
      return any(colour > 0);
    }
  }
  return false;
}

// Ripples of glass and water where a ray meets them: the slope of the surface, and how it changes around that point.
struct Ripples {
  float2 slope;
  float focus;  // above 0 the light is gathered, below it is spread
  bool found;
};
Ripples RipplesAt(Instance i, uint primitive, float2 barycentrics, bool water) {
  Ripples o = (Ripples)0;
  if (!(i.kind & kTextured)) return o;
  const float2 uv = Coordinate(Corners(i, primitive), barycentrics);
  [unroll] for (uint k = 0; k < 2; ++k) {
    const uint which = k ? i.textures >> 16 : i.textures & 0xFFFF;
    if (!which || !IsBumps(Texel(which, uv, 12.0).rgb)) continue;
    const float2 drift = water ? float2(0.013, 0.021) * seconds : 0.0;
    const float e = 1.0 / 64.0;
    const float2 here = (Texel(which, uv + drift, 1.0).rg + Texel(which, uv * 1.7 - drift.yx, 1.0).rg) - 1.0;
    const float2 right = (Texel(which, uv + drift + float2(e, 0), 1.0).rg + Texel(which, (uv + float2(e, 0)) * 1.7 - drift.yx, 1.0).rg) - 1.0;
    const float2 below = (Texel(which, uv + drift + float2(0, e), 1.0).rg + Texel(which, (uv + float2(0, e)) * 1.7 - drift.yx, 1.0).rg) - 1.0;
    o.slope = here;
    o.found = true;
    o.focus = (right.x - here.x) + (below.y - here.y);
    return o;
  }
  return o;
}

// Glass and water in front of a pixel: what they mirror, and how they bend what is behind them.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void glass(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  output[id.xy] = 0;
  output4[id.xy] = 0;
  const uint2 at = PixelOf(id.xy);
  const float g = guide[id.xy].w;
  RayDesc r;
  r.Origin = now.eye;
  r.Direction = Direction(now, Ndc(at + 0.5, size));
  r.TMin = 1.0;
  r.TMax = g > 0 ? g * 0.999 : 1e5;
  const float3 towards = normalize(r.Direction);
  Hit pane = (Hit)0;
  Ripples ripples = (Ripples)0;
  bool water = false, met = false;
  float far = 0, number = 0;
  // Fog and light shafts are transparent as well: the look goes on through them.
  for (uint layer = 0; layer < 5 && !met; ++layer) {
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(scene, 0, kGlass, r);
    FOLLOW(q)
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return;
    far = q.CommittedRayT();
    const Instance i = instances[q.CommittedInstanceID()];
    pane = Found(q.CommittedInstanceID(), q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), r.Origin, r.Direction, far);
    water = pane.n.z > 0.85;
    ripples = RipplesAt(i, q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), water);
    met = i.kind & kShiny || (water && ripples.found);
    number = i.channel + 1;
    r.TMin = far * 1.0002 + 0.05;
  }
  if (!met) return;
  // Water is often several sheets close to each other. They are numbered as the game draws them, and what is mirrored goes
  // over the last one.
  {
    RayDesc all = r;
    all.TMin = 1.0;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(scene, 0, kGlass, all);
    while (q.Proceed()) {
      if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
      const Instance i = instances[q.CandidateInstanceID()];
      const Triangle c = Corners(i, q.CandidatePrimitiveIndex());
      if (i.kind & kShiny || abs(normalize(cross(c.b - c.a, c.c - c.a)).z) > 0.85) number = max(number, i.channel + 1);
    }
  }
  const float3 side = normalize(cross(pane.n, abs(pane.n.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0))), up = cross(side, pane.n);
  const float3 n = normalize(pane.n + (side * ripples.slope.x + up * ripples.slope.y) * (water ? 0.12 : 0.05));

  uint seed = Mix(id.x + Mix(id.y + Mix(frame * 11 + 5)));
  const float3 own = lit.SampleLevel(smooth_clamp, (at + 0.5) / size, 0);
  const float seen = 0.04 + 0.8 * pow(1.0 - saturate(-dot(towards, n)), 5.0);
  RayDesc m;
  m.Origin = pane.p + pane.n * 0.5;
  m.Direction = reflect(towards, n);
  if (dot(m.Direction, pane.n) < 0.02) m.Direction = reflect(towards, pane.n);
  m.TMin = 0.0;
  m.TMax = 6000.0;
  RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> f;
  f.TraceRayInline(scene, 0, kSolid, m);
  FOLLOW(f)
  float3 mirrored_light = Brightness(own) * 0.5;
  // What is painted behind a level gets its clouds and haze last: far away, the finished picture is right.
  float3 sky;
  if ((f.CommittedStatus() != COMMITTED_TRIANGLE_HIT || f.CommittedRayT() > 2500.0) && Sky(m.Direction, sky)) {
    mirrored_light = sky;
  } else if (f.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
    float3 there;
    if (LightAt(Found(f.CommittedInstanceID(), f.CommittedPrimitiveIndex(), f.CommittedTriangleBarycentrics(), m.Origin, m.Direction, f.CommittedRayT()), seed, there))
      mirrored_light = there;
  }
  output[id.xy] = float4(min(mirrored_light, 6.0) * seen, seen);
  output4[id.xy] = float4(0, 0, number, 0);

  // The ray that goes on through it is bent; what it meets is looked for on the screen.
  RayDesc t;
  t.Origin = pane.p - pane.n * 0.5;
  t.Direction = refract(towards, n, water ? 1.0 / 1.33 : 1.0 / 1.5);
  // A thin pane bends the light back on its other side: only its unevenness is left.
  if (!water && any(t.Direction != 0)) t.Direction = normalize(towards + t.Direction - refract(towards, pane.n, 1.0 / 1.5));
  t.TMin = 0.0;
  t.TMax = 3000.0;
  if (all(t.Direction == 0)) return;
  RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> b;
  b.TraceRayInline(scene, 0, kSolid, t);
  FOLLOW(b)
  if (b.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return;
  const float3 behind = Project(now, t.Origin + b.CommittedRayT() * t.Direction);
  if (behind.z < 1.0 || any(behind.xy < 0.002) || any(behind.xy > 0.998)) return;
  const float d = depth_buffer[uint2(behind.xy * size)];
  if (!IsSky(d) && ViewDepth(d) > far) output4[id.xy] = float4(clamp(behind.xy - (at + 0.5) / size, -0.06, 0.06), number, 0);
}

// Light that ripples of water or glass gather into lines, on what is close above or below them.
float Caustics(float3 p) {
  float sum = 0;
  [unroll] for (uint k = 0; k < 2; ++k) {
    RayDesc r;
    r.Origin = p;
    r.Direction = float3(0.12, 0.07, k ? 1 : -1);
    r.TMin = 1.0;
    r.TMax = 900.0;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(scene, 0, kGlass, r);
    FOLLOW(q)
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) continue;
    const float t = q.CommittedRayT();
    const float focus = RipplesAt(instances[q.CommittedInstanceID()], q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), true).focus;
    if (!(instances[q.CommittedInstanceID()].kind & kShiny) && focus == 0) continue;
    sum += (min(1.0 / max(abs(1.0 - focus * min(t, 200.0) * 0.06), 0.2), 5.0) - 1.0) * saturate(1.0 - t / 900.0);
  }
  return sum;
}

// Light seen in the finished picture is kept by place, for the time when that place is out of sight.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void remember(uint3 id : SV_DispatchThreadID) {
  const uint2 pixel = id.xy * 4 + uint2(frame & 3, frame >> 2 & 3);
  if (any(pixel >= ray_size)) return;
  const float4 g = guide[pixel];
  if (g.w <= 0) return;
  const uint2 at = PixelOf(pixel);
  const float2 uv = (at + 0.5) / size;
  const float3 base = lit.SampleLevel(smooth_clamp, uv, 0);
  float3 light_here = base + max(after.SampleLevel(smooth_clamp, uv, 0) - base, 0.0) * 0.4;
  if (path) light_here = base;  // see send_on
  uint seed = Mix(id.x + Mix(id.y + Mix(frame * 7 + 3)));
  const uint2 place = Place(Position(at + 0.5, g.w), g.xyz), known = memory.Load2(place.x);
  if (known.x == place.y)
    memory.Store(place.x + 4, PackLight(lerp(UnpackLight(known.y), light_here, 0.1)));
  else if (known.x == 0 || Random(seed) < 0.1)
    memory.Store2(place.x, uint2(place.y, PackLight(light_here)));
}

[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void trace(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const float4 g = guide[id.xy];
  output[id.xy] = float4(0, 0, 0, 1);
  output2[id.xy] = 0;
  if (g.w <= 0) return;
  const uint2 at = PixelOf(id.xy);
  const float3 p = Position(at + 0.5, g.w), n = g.xyz;
  const float3 own = lit.SampleLevel(smooth_clamp, (at + 0.5) / size, 0);
  uint seed = Mix(id.x + Mix(id.y + Mix(frame)));
  float4 sum = 0;
  for (uint k = 0; k < samples; ++k) {
    RayDesc r;
    r.Origin = p + n * (0.15 + 0.0008 * g.w);
    r.Direction = AroundNormal(n, float2(Random(seed), Random(seed)));
    r.TMin = 0.0;
    r.TMax = 5000.0;
    float4 found = float4(0, 0, 0, 1);
    float share = 1.0;
    // A path goes on where nothing is known about the light of the thing it met.
    for (uint bounce = 0; bounce < 3; ++bounce) {
      RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
      q.TraceRayInline(scene, 0, 3, r);
      FOLLOW(q)
      if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) break;
      const Hit h = Found(q.CommittedInstanceID(), q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), r.Origin, r.Direction, q.CommittedRayT());
      if (bounce == 0) {
        const float x = min(q.CommittedRayT() / reach, 1.0);
        found.a = 1.0 - (1.0 - x * x) * (1.0 - x * x);
      }
      float3 colour;
      if (LightAt(h, seed, colour)) {
        found.rgb = min(colour, 1.5) * share;
        break;
      }
      share *= 0.6;
      if (bounce + 1 >= (samples > 1 ? 3u : 1u)) {
        found.rgb = Brightness(own) * share;  // never seen: as bright as here, a little less
        break;
      }
      r.Origin = h.p + h.n * 0.3;
      r.Direction = AroundNormal(h.n, float2(Random(seed), Random(seed)));
    }
    sum += found;
  }
  output[id.xy] = sum / samples;
  output2[id.xy] = float2(Brightness(own), 0);
}

float SameSurface(float4 a, float3 pa, float4 b, float3 pb, float tolerance) {
  return exp(-abs(dot(a.xyz, pb - pa)) / tolerance) * pow(saturate(dot(a.xyz, b.xyz)), 16.0);
}
// Pictures of the traced size reach a little over the edge of the picture.
static const float2 past_scale = float2(size) / (float2(ray_size) * cell);
float3 HalfPosition(int2 at, float w) { return Position(at * int(cell) + 0.5, w); }

// What was gathered for this place so far, and over how many frames. Around a thin thing hardly a cell shows the same as a
// frame ago: then the cells next to it are asked as well.
bool Past(float3 was, float4 g, out float4 past, out float frames) {
  const float2 at = was.xy * size / cell - 0.5 / cell;  // a traced pixel stands at the first of its cell
  const int2 corner = int2(floor(at));
  const float2 f = at - corner;
  float weight = 0;
  past = 0;
  frames = 0;
  [unroll] for (uint i = 0; i < 4; ++i) {
    const int2 o = int2(i & 1, i >> 1), c = corner + o;
    if (any(c < 0) || any(c >= int2(ray_size))) continue;
    const float4 pg = past_guide[c];
    if (pg.w <= 0 || abs(pg.w - was.z) > 0.02 * was.z + 0.5 || dot(pg.xyz, g.xyz) < 0.7) continue;
    const float k = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y) + 1e-4;
    past += past_light[c] * k;
    frames += past_about[c].y * k;
    weight += k;
  }
  if (weight < 0.01) {
    [unroll] for (int y = -1; y <= 2; ++y)
      [unroll] for (int x = -1; x <= 2; ++x) {
        const int2 c = corner + int2(x, y);
        if (any(c < 0) || any(c >= int2(ray_size))) continue;
        const float4 pg = past_guide[c];
        if (pg.w <= 0 || abs(pg.w - was.z) > 0.02 * was.z + 0.5) continue;
        const float k = saturate(dot(pg.xyz, g.xyz) + 0.3) / (1.0 + dot(at - c, at - c)) + 1e-4;
        past += past_light[c] * k;
        frames += past_about[c].y * k;
        weight += k;
      }
  }
  if (weight < 0.01) return false;
  past /= weight;
  frames /= weight;
  return true;
}

// Everything transparent that glowed in the last frame becomes lamps: fire, sparks, muzzle flashes, signs. A lamp is as
// bright as the picture got where it was drawn. Large ones are cut into pieces.
static const uint kLamps = 2048, kSparks = 1536;  // the list, and how much of it is for what burns in the picture now: the rest is for the kept fires

void AddLamp(float3 middle, float area, float dark) {
  const float3 at = Project(before, middle);
  if (at.z < 5.0 || any(at.xy < 0.0) || any(at.xy > 1.0)) return;
  const float3 all = Finished(at.xy), behind = lit.SampleLevel(smooth_clamp, at.xy, 0);
  const float3 light = all * saturate(1.0 - max(Brightness(behind) * 1.5, dark) / max(Brightness(all), 1e-3));
  if (Brightness(light) < 0.01) return;
  uint n;
  lamps.InterlockedAdd(0, 1, n);
  if (n >= kSparks) return;
  lamps.Store4(16 + n * 32, asuint(float4(middle - travel, area)));
  lamps.Store4(32 + n * 32, asuint(float4(light, 0)));
}

[RootSignature(ROOT)]
[numthreads(64, 1, 1)]
void find_lamps(uint3 id : SV_DispatchThreadID) {
  if (id.x == 0 && step_size == 0) {
    tally.Store(32, lamps.Load(0));
    tally.Store(36, lamps.Load(4));
    lamps.Store(0, 0);
  }
  if (step_size == 0) {
    // A sprite: four corners.
    if (id.x * 4 + 3 >= spark_count) return;
    float3 c[4];
    [unroll] for (uint i = 0; i < 4; ++i) c[i] = asfloat(sparks.Load3((id.x * 4 + i) * 12));
    const float area = length(cross(c[2] - c[0], c[3] - c[1])) * 0.5;
    if (!(area > 1.0) || !(area < 1e7)) return;
    const uint cuts = area > 40000.0 ? 4 : area > 2500.0 ? 2 : 1;
    for (uint k = 0; k < cuts * cuts; ++k) {
      const float2 f = (float2(k % cuts, k / cuts) + 0.5) / cuts;
      AddLamp(lerp(lerp(c[0], c[1], f.x), lerp(c[3], c[2], f.x), f.y), area / (cuts * cuts), 0.5);  // smoke and dust do not shine
    }
  } else {
    if (id.x * 3 + 2 >= glow_count) return;
    float3 c[3];
    [unroll] for (uint i = 0; i < 3; ++i) c[i] = asfloat(sparks.Load3((step_size + id.x * 3 + i) * 12));
    const float area = length(cross(c[1] - c[0], c[2] - c[0])) * 0.5;
    if (!(area > 1.0) || !(area < 1e7)) return;
    const uint cuts = area > 40000.0 ? 8 : area > 2500.0 ? 3 : 1;
    for (uint y = 0; y < cuts; ++y)
      for (uint x = 0; x < 2 * (cuts - y) - 1; ++x) {
        // Small triangles in rows, every second one upside down.
        const float third = x & 1 ? 2.0 / 3.0 : 1.0 / 3.0;
        const float2 f = float2(x / 2 + third, y + third) / cuts;
        AddLamp(c[0] + f.x * (c[1] - c[0]) + f.y * (c[2] - c[0]), area / (cuts * cuts), 0.1);
      }
  }
}

// The game draws no fire that is out of sight, but the street is still lit by it. So path tracing keeps what burns by its place
// in the world, in boxes. It goes out when its place can be seen and nothing burns there.
// Each box: key, corner, size, light, for how many frames it burned, where in it; then the sums of one frame.
static const uint kFires = 1024, kFiresAt = kOpenAt + 16 + kAround * kUp * 4, kFireBytes = 64, kLasting = 25;
static const float kFireBox = 128.0;

[RootSignature(ROOT)]
[numthreads(64, 1, 1)]
void keep_fires(uint3 id : SV_DispatchThreadID) {
  uint unused;
  if (step_size == 0) {  // sum up what burned in the last frame
    if (id.x >= min(lamps.Load(0), kSparks)) return;
    const float4 a = asfloat(lamps.Load4(16 + id.x * 32));
    const float3 light = min(asfloat(lamps.Load3(32 + id.x * 32)), 60.0), place = (a.xyz - origin) / kFireBox, corner = floor(place);
    const int3 c = int3(corner);
    const uint key = Mix(uint(c.x) + Mix(uint(c.y) + Mix(uint(c.z)))) | 1;
    for (uint i = 0; i < 8; ++i) {
      const uint at = kFiresAt + ((key >> 1) + i & kFires - 1) * kFireBytes;
      uint was;
      lamps.InterlockedCompareExchange(at, 0, key, was);
      if (was && was != key) continue;
      if (!was) lamps.Store3(at + 4, asuint(corner * kFireBox));
      const float size = min(a.w, 1e5);
      const uint3 where = uint3((place - corner) * size * 4.0), much = uint3(light * size * 4.0);
      lamps.InterlockedAdd(at + 32, uint(size * 4.0) + 1, unused);
      lamps.InterlockedAdd(at + 36, where.x, unused);
      lamps.InterlockedAdd(at + 40, where.y, unused);
      lamps.InterlockedAdd(at + 44, where.z, unused);
      lamps.InterlockedAdd(at + 48, much.x, unused);
      lamps.InterlockedAdd(at + 52, much.y, unused);
      lamps.InterlockedAdd(at + 56, much.z, unused);
      return;
    }
    return;
  }
  if (id.x >= kFires) return;
  const uint at = kFiresAt + id.x * kFireBytes;
  if (step_size == 3) {  // another level
    lamps.Store4(at, 0);
    lamps.Store4(at + 16, 0);
    return;
  }
  if (step_size == 1) lamps.InterlockedMin(0, kSparks, unused);  // it counted those that found no place too
  if (!lamps.Load(at)) return;
  const float3 corner = asfloat(lamps.Load3(at + 4));
  float whole = asfloat(lamps.Load(at + 16));
  float3 light = UnpackLight(lamps.Load(at + 20));
  uint burned = lamps.Load(at + 24);
  const uint packed = lamps.Load(at + 28);
  float3 inside = float3(packed & 1023, packed >> 10 & 1023, packed >> 20 & 1023) / 1023.0;
  if (step_size == 1) {
    const uint4 s = lamps.Load4(at + 32);
    const uint3 much = lamps.Load3(at + 48);
    lamps.Store4(at + 32, 0);
    lamps.Store3(at + 48, 0);
    const float3 now_inside = s.x ? saturate(float3(s.yzw) / s.x) : inside, now_light = s.x ? float3(much) / s.x : 0.0;
    const float now_whole = s.x / 4.0;
    // Whether its place can be looked at now.
    const float3 on = Project(now, corner + inside * kFireBox + origin);
    bool open = on.z > 5.0 && all(on.xy > 0.06) && all(on.xy < 0.94);
    if (open) {
      const float d = depth_buffer[uint2(on.xy * size)];
      open = IsSky(d) || ViewDepth(d) > on.z * 0.97 - 20.0;
    }
    float share = 0.0;
    if (!burned) share = 1.0;
    else if (now_whole * Brightness(now_light) > whole * Brightness(light)) share = 0.3;
    else if (open || burned < kLasting) share = s.x ? 0.12 : 0.25;  // half out of sight is not half as bright
    if (s.x) {
      whole = lerp(whole, now_whole, share);
      inside = lerp(inside, now_inside, share);
      burned = min(burned + 1, 1000);
    }
    light = lerp(light, now_light, share);
    if (!(Brightness(light) >= 0.004) || !(whole < 1e7) || length(corner + origin - now.eye) > 20000.0) {
      lamps.Store(at, 0);
      lamps.Store(at + 24, 0);
      return;
    }
    const uint3 q = uint3(round(saturate(inside) * 1023.0));
    lamps.Store4(at + 16, uint4(asuint(whole), PackLight(light), burned, q.x | q.y << 10 | q.z << 20));
    return;
  }
  uint n;
  lamps.InterlockedAdd(0, 1, n);
  if (n >= kLamps) return;
  lamps.Store4(16 + n * 32, asuint(float4(corner + inside * kFireBox + origin, whole)));
  // The makers of a level put lamps where it burns for long: at full strength a fire would count twice.
  lamps.Store4(32 + n * 32, asuint(float4(light * 0.5, 0)));
}

// The light of what glows: fire, sparks, muzzle flashes, signs.
float3 FromGlow(float3 p, float3 n, float3 from, inout uint seed, inout float4 way) {
  // One of the lamps, chosen among a few by how much it matters here.
  const uint count = min(lamps.Load(0), kLamps);
  float3 shine = 0;
  RayDesc r;
  r.Origin = from;
  if (count) {
    float sum = 0;
    float3 chosen = 0, chosen_light = 0;
    float chosen_weight = 0, chosen_size = 0;
    const uint tries = samples > 1 ? 32 : 12;
    for (uint k = 0; k < tries; ++k) {
      const uint which = min(uint(Random(seed) * count), count - 1);
      const float4 a = asfloat(lamps.Load4(16 + which * 32));
      const float3 light = asfloat(lamps.Load3(32 + which * 32));
      const float3 to = a.xyz - p;
      const float d2 = dot(to, to) + a.w;
      const float matters = Brightness(light) * a.w / d2 * (max(dot(normalize(to), n), 0.0) + 0.02);
      sum += matters;
      if (Random(seed) * sum < matters) {
        chosen = a.xyz;
        chosen_light = light * a.w / d2 * max(dot(normalize(to), n), 0.0);
        chosen_weight = matters;
        chosen_size = sqrt(a.w);
      }
    }
    if (chosen_weight > 0) {
      const float3 aim = chosen + (AroundNormal(float3(0, 0, 0.001), float2(Random(seed), Random(seed)))) * chosen_size * 0.3;
      const float3 to = aim - r.Origin;
      const float far = length(to);
      r.Direction = to / far;
      r.TMin = 0.0;
      r.TMax = far * 0.97;
      if (!IsRay(r.Origin, r.Direction, r.TMax)) return 0;
      RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
      q.TraceRayInline(scene, 0, kSolid, r);
      FOLLOW(q)
      if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        shine = chosen_light * (sum / tries * count / chosen_weight) * 0.45;
      // A wall right behind a glowing sheet gets no brighter than the sheet.
      shine /= 1.0 + Brightness(shine) * 0.5;
    }
  }
  shine = min(shine, 20.0);
  if (any(shine > 0)) way += float4(r.Direction, 1.0 / max(dot(r.Direction, n), 0.1)) * Brightness(shine) * glow_strength;
  return shine;
}

// Path tracing: all light that arrives at a surface, straight and over other surfaces.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void follow_paths(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  output[id.xy] = 0;
  output4[id.xy] = 0;
  output5[id.xy] = 0;
  float4 g = guide[id.xy];
  const float4 m = material[id.xy];
  if (g.w <= 0 || uint(m.w) & kUnlit) return;
  const uint2 at = PixelOf(id.xy);
  const float3 p = Position(at + 0.5, g.w);
  const float off = 0.3 + 0.0012 * g.w;
  const bool person = uint(m.w) & kPerson;
  uint seed = Mix(id.x + Mix(id.y + Mix(frame * 13 + 7)));
  // Cloth and leaves let light through: now and then the other side is looked at instead.
  float through = 1.0;
  if ((uint(m.w) & (kTwoSided | kHoles | kPerson)) == (kTwoSided | kHoles)) {
    const bool behind = Random(seed) < 0.4;
    through = behind ? 1.5 : 1.0 / 0.6;
    if (behind) g.xyz = -g.xyz;
  }
  const bool behind = through == 1.5;
  // Without the bumps of the material: they are finer than what is traced here, and come in when the light is laid on.
  // What only just came into sight has no earlier frames to lean on: it gets more rays instead.
  const float3 was = Project(before, p + travel);
  bool known = has_past && was.z > 1.0 && all(was.xy > 0.0) && all(was.xy < 1.0);
  if (known) {
    const float4 pg = past_guide[uint2(was.xy * size / cell)];
    known = pg.w > 0 && abs(pg.w - was.z) < 0.03 * was.z + 1.0;
  }
  const uint rays = known ? samples : 4;
  float3 goes_on;
  float4 way = 0, no_way = 0, straight = 0;
  for (uint j = 0; j < rays; ++j) {
    const float3 lit_by = FromLamps(p, g.xyz, off, person, seed, goes_on, way), shone_on = FromGlow(p, g.xyz, p + g.xyz * off, seed, way) * glow_strength;
    straight += float4(lit_by + shone_on, Brightness(goes_on + shone_on));  // see send_on
  }
  output4[id.xy] = min(through / rays * straight, 30.0);
  // The game lights its characters more than their surroundings, so that they stand out in the dark.
  if (smoothed && person) way *= 1.6;

  const float boost = Boost();
  float3 sum = 0;
  float first = 0;
  for (uint k = 0; k < rays; ++k) {
    RayDesc r;
    r.Origin = p + g.xyz * off;
    r.Direction = AroundNormal(g.xyz, float2(Random(seed), Random(seed)));
    const float3 leaves = r.Direction;
    r.TMin = 0.0;
    r.TMax = 1e5;
    float3 share = 1.0, found = 0;
    for (uint bounce = 0; bounce < 3; ++bounce) {
      if (!IsRay(r.Origin, r.Direction, r.TMax)) break;
      RayQuery<RAY_FLAG_NONE> q;
      q.TraceRayInline(scene, 0, kSolid, r);
      FOLLOW(q)
      if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
        found += share * SkyLight(r.Direction);
        break;
      }
      if (bounce == 0) first += min(q.CommittedRayT(), 1000.0);
      Hit h = Found(q.CommittedInstanceID(), q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), r.Origin, r.Direction, q.CommittedRayT());
      // The back of a wall: this ray left the room through a hole that the game does not show.
      if (!q.CommittedTriangleFrontFace() && !(h.kind & kTwoSided)) break;
      // The picture has more detail, which only matters close by; farther away the memory keeps the light the same however the
      // camera turns.
      float3 there, kept;
      const bool known_place = Kept(h, seed, kept), in_picture = SeenLast(h, there);
      if (known_place || in_picture) {
        found += share * (!known_place ? there : !in_picture ? kept : lerp(there, kept, saturate(q.CommittedRayT() / 200.0 - 0.25)));
        break;
      }
      h.colour = min(h.colour * boost, 0.55);
      FromLamps(h.p, h.n, 0.5, h.kind & kPerson, seed, goes_on, no_way);
      found += share * h.colour * (goes_on + FromGlow(h.p, h.n, h.p + h.n * 0.5, seed, no_way) * glow_strength);
      share *= h.colour;
      r.Origin = h.p + h.n * 0.5;
      r.Direction = AroundNormal(h.n, float2(Random(seed), Random(seed)));
    }
    found = min(found, 8.0);
    sum += found;
    way += float4(leaves, 1.0 / max(dot(leaves, g.xyz), 0.2)) * Brightness(found) * bounce_strength * (smoothed && person ? 2.6 : 1.0);
  }
  output[id.xy] = float4(sum * through, first) / rays;
  way /= rays;
  if (behind) way.xyz -= 2.0 * dot(way.xyz, g.xyz) * g.xyz;  // as if it came from the side that is seen
  if (smoothed) {
    const float3 bounced = sum * bounce_strength, raw = (straight.rgb * (person ? 1.6 : 1.0) + bounced * (person ? 2.6 : 1.0)) * through / rays;
    const float3 all = Brightness(raw) < 1e6 ? min(raw, 30.0) : 0.0;
    output[id.xy] = float4(all, first / rays);
    // And in the fourth part how much of it goes on from here, see send_on.
    output5[id.xy] = float4(way.xyz * min(through, 30.0 / max(length(way.xyz), 1e-4)),
                            min((straight.a + Brightness(bounced)) * through / rays / max(Brightness(all), 1e-4), 4.0));
    return;
  }
  output5[id.xy] = way * min(through, 200.0 / max(way.w, 1e-4));
}

// What the denoiser has to know of each traced pixel: normal and what must not be mixed, motion, depth.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void hand_over(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const float4 g = guide[id.xy];
  const uint kind = uint(material[id.xy].w);
  output[id.xy] = 0;
  output4[id.xy] = 0;
  output5[id.xy] = 1e7;  // sky and what glows by itself get no light
  if (g.w <= 0 || kind & kUnlit) return;
  const float3 n = g.xyz / (abs(g.x) + abs(g.y) + abs(g.z));
  output[id.xy] = float4((n.x + n.y + 1.0) * 0.5, (n.y - n.x + 1.0) * 0.5, n.z < 0 ? 0 : 1, kind & kPerson ? 1.0 / 3.0 : 0);
  const float3 p = Position(PixelOf(id.xy) + 0.5, g.w), was = Project(before, p + travel);
  output4[id.xy] = float4(was.xy - Project(now, p).xy, was.z - g.w, 0);
  const float2 moved = about[PixelOf(id.xy)];  // in pixels, of what moves by itself
  if (moves && moved.x < 5000.0) output4[id.xy] = float4(moved / size + shaken, 0, 0);
  output5[id.xy] = g.w;
}

// The normal of every single pixel with its bumps, and whether it moves or glows.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void bumps(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  output[id.xy] = 0;
  output4[id.xy] = 0;
  const float d = depth_buffer[id.xy];
  if (IsSky(d)) return;
  const float w = ViewDepth(d);
  const uint2 corner = min(id.xy / cell, ray_size - 1);
  float3 n = guide[corner].xyz;
  uint kind = uint(material[corner].w);
  RayDesc r;
  r.Origin = now.eye;
  r.Direction = Direction(now, Ndc(id.xy + 0.5, size));
  r.TMin = w * 0.99 - 1.0;
  r.TMax = w * 1.01 + 1.0;
  RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
  q.TraceRayInline(scene, 0, kDrawn, r);
  FOLLOW(q)
  if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
    const Instance i = instances[q.CommittedInstanceID()];
    const Triangle t = Corners(i, q.CommittedPrimitiveIndex());
    const float3 across = cross(t.b - t.a, t.c - t.a);
    n = dot(across, across) > 1e-12 ? normalize(across) : -normalize(r.Direction);
    const float facing = dot(n, normalize(r.Direction));
    if (facing > 0) n = -n;
    const float3 bumpy = Bumpy(i, q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), n, w, 1.0 / sqrt(max(abs(facing), 0.06)));
    kind = i.kind;
    // The game drew it without its colour: that comes from the texture. Never quite black, which stands for none.
    if (kind & kBlank)
      output4[id.xy] = float4(max(Found(q.CommittedInstanceID(), q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), r.Origin, r.Direction, w * 0.3).colour, 0.002), 0);
    // Round things are made of flat triangles: the normals around take the edges off, and the bumps go on top.
    float3 round = n * 0.5;
    [unroll] for (int y = -2; y <= 2; ++y)
      [unroll] for (int x = -2; x <= 2; ++x) {
        const float4 g = guide[clamp(int2(corner) + int2(x, y), 0, int2(ray_size) - 1)];
        if (g.w > 0) round += g.xyz * saturate(dot(g.xyz, n) * 3.0 - 1.8) * exp(-abs(g.w - w) / (1.0 + 0.01 * w) - (x * x + y * y) * 0.2);
      }
    n = normalize(normalize(round) + bumpy - n);
  } else if (kind & kBlank) {
    output4[id.xy] = 0.02;
  }
  // The game drew it with a lamp at the viewer, see TakeApart.
  if (kind & kHeldLamp) output4[id.xy] = max(dot(n, -normalize(Direction(now, 0))), 0.3);
  output[id.xy] = float4(n * 0.5 + 0.5, ((kind & (kUnlit | kBlank) ? 1 : 0) + (kind & kPerson ? 2 : 0)) / 3.0);
}

// Shadows of the things the game casts shadows for, and the light of what glows.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void direct(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  output[id.xy] = float4(0, 0, 0, 1);
  output2[id.xy] = 0;
  const float4 g = guide[id.xy];
  if (g.w <= 0) return;
  const uint2 at = PixelOf(id.xy);
  const float w = ViewDepth(depth_buffer[at]);
  const float3 p = Position(at + 0.5, w), n = material[id.xy].xyz;
  uint seed = Mix(id.x + Mix(id.y + Mix(frame * 5 + 2)));
  RayDesc r;
  r.Origin = p + g.xyz * (0.3 + 0.0015 * w);

  float left = 1.0;
  for (uint i = 0; i < shadow_count; ++i) {
    const Shadow s = shadows[i];
    const float away = length(p - s.middle) * s.size;
    if (away > 1.0) continue;
    const float3 to = s.is_place ? s.light - p : s.light;
    const float far = length(to);
    const float3 l = to / far;
    const float facing = dot(n, l);
    if (facing < 0.02) continue;
    r.Direction = normalize(l + AroundNormal(l, float2(Random(seed), Random(seed))) * 0.03);
    r.TMin = 0.5;
    r.TMax = s.is_place ? far : 1e5;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline(scene, 0, s.casters, r);
    FOLLOW(q)
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) continue;
    const float edge = max(away * 2.8333 - 1.8333, 0.0), fade = (1.0 - edge * edge) * smoothstep(0.02, 0.2, facing);
    left *= lerp(1.0, s.dark, fade * shadow_strength);
  }
  if (uint(material[id.xy].w) & kMoving) left = lerp(1.0, left, 0.6);

  float4 no_way = 0;
  float3 shine = FromGlow(p, n, r.Origin, seed, no_way);
  if (glass_count) shine += max(Caustics(p + g.xyz * 0.5), 0.0) * lit.SampleLevel(smooth_clamp, (at + 0.5) / size, 0) * 1.5;
  output[id.xy] = float4(min(shine, 20.0), left);
}

[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void gather_direct(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const float4 g = guide[id.xy], fresh = light[id.xy];
  output[id.xy] = fresh;
  output2[id.xy] = float2(0, 1);
  if (g.w <= 0 || !has_past) return;
  const float3 was = Project(before, HalfPosition(id.xy, g.w) + travel);
  if (was.z < 1.0 || any(was.xy < 0.0) || any(was.xy > 1.0)) return;
  float4 past;
  float frames;
  if (!Past(was, g, past, frames)) return;
  // Flashes last a frame or two and shadows walk: the past only counts as far as the neighbourhood agrees with it.
  float4 mean = 0, square = 0;
  float count = 0;
  [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x) {
      const int2 at = clamp(int2(id.xy) + int2(x, y), 0, int2(ray_size) - 1);
      if (abs(guide[at].w - g.w) > 0.05 * g.w + 2.0) continue;  // something else
      const float4 c = light[at];
      mean += c;
      square += c * c;
      ++count;
    }
  mean /= count;
  square /= count;
  // A few cells of a thin thing say little about it.
  const float4 spread = sqrt(max(square - mean * mean, 0.0)) * lerp(2.0, 0.6, saturate(count / 20.0)) + float4(0.002, 0.002, 0.002, 0.02);
  past = clamp(past, mean - spread, mean + spread);
  frames = min(frames + 1.0, 12.0);
  output[id.xy] = lerp(past, fresh, 1.0 / frames);
  output2[id.xy] = float2(0, frames);
}

// What a surface mirrors.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void mirror(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  output[id.xy] = 0;
  output2[id.xy] = 0;
  const float4 g = guide[id.xy], m = material[id.xy];
  const uint kind = uint(m.w);
  if (g.w <= 0 || !kind) return;
  const uint2 at = PixelOf(id.xy);
  const float3 p = Position(at + 0.5, g.w), towards = normalize(p - now.eye);
  // Seen from far away the bumps are smaller than a pixel.
  // With path tracing the bumps come in later, for every pixel.
  const float3 n = path ? g.xyz : normalize(lerp(g.xyz, m.xyz, 0.6 * saturate(1500.0 / g.w)));
  const bool shiny = kind & kShiny;
  // What is rough does not show an image, it only gets brighter, and that is in the bounced light.
  if (path && !shiny) return;
  const float facing = saturate(-dot(towards, n));
  const float seen = (shiny ? 0.05 : 0.02) + (shiny ? 0.75 : 0.3) * pow(1.0 - facing, 5.0);
  if (seen < (shiny ? 0.055 : 0.03)) return;
  uint seed = Mix(id.x + Mix(id.y + Mix(frame * 3 + 1)));
  const float3 own = lit.SampleLevel(smooth_clamp, (at + 0.5) / size, 0);
  const float rough = shiny ? 0.035 : 0.12;
  const uint rays = samples > 1 ? 2 : 1;
  float4 sum = 0;
  float sure = 0;
  for (uint k = 0; k < rays; ++k) {
    const float3 facet = normalize(n + rough * (AroundNormal(n, float2(Random(seed), Random(seed))) - n));
    RayDesc r;
    r.Origin = p + g.xyz * (0.15 + 0.0008 * g.w);
    r.Direction = reflect(towards, facet);
    if (dot(r.Direction, g.xyz) < 0.02) r.Direction = reflect(towards, g.xyz);
    r.TMin = 0.0;
    r.TMax = 4000.0;
    RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
    q.TraceRayInline(scene, 0, kSolid, r);
    FOLLOW(q)
    float3 colour = Brightness(own) * 0.5;
    float t = 4000.0, known = 0.3;
    if (path) {
      colour = SkyLight(r.Direction);
      known = 1.0;
    }
    float3 sky;
    if ((q.CommittedStatus() != COMMITTED_TRIANGLE_HIT || q.CommittedRayT() > 2500.0) && Sky(r.Direction, sky)) {
      colour = sky;
      known = 0.7;
    } else if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
      t = q.CommittedRayT();
      const Hit h = Found(q.CommittedInstanceID(), q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), r.Origin, r.Direction, t);
      float3 there;
      if (LightAt(h, seed, there)) {
        colour = there;
        known = 1.0;
      }
    }
    sum += float4(min(colour, path ? 2.5 : 6.0), t);
    sure += known;
  }
  output[id.xy] = sum / rays;
  output2[id.xy] = float2(seen * sure / rays, 0);
}

[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void gather_mirror(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const float4 g = guide[id.xy], fresh = light[id.xy];
  const float seen = about[id.xy].x;
  output[id.xy] = fresh;
  output2[id.xy] = float2(seen, 1);
  if (g.w <= 0 || !has_past || seen <= 0) return;
  // A mirrored thing moves over the screen like one that stands behind the surface.
  const float3 p = HalfPosition(id.xy, g.w);
  const float3 behind = p + normalize(p - now.eye) * min(fresh.a, 2000.0);
  const float3 was = Project(before, behind + travel), surface_was = Project(before, p + travel);
  if (was.z < 1.0 || any(was.xy < 0.0) || any(was.xy > 1.0)) return;
  const int2 at = int2(was.xy * size / cell);
  const float4 pg = past_guide[at];
  if (pg.w <= 0 || dot(pg.xyz, g.xyz) < 0.95 || abs(pg.w - surface_was.z) > 0.15 * surface_was.z) return;
  float3 low = fresh.rgb, high = fresh.rgb;
  [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x) {
      const float3 c = light[clamp(int2(id.xy) + int2(x, y) * 2, 0, int2(ray_size) - 1)].rgb;
      low = min(low, c);
      high = max(high, c);
    }
  const float4 past = past_light.SampleLevel(smooth_clamp, was.xy * past_scale, 0);
  const float frames = min(past_about[at].y + 1.0, 16.0);
  output[id.xy] = lerp(float4(clamp(past.rgb, low * 0.8, high * 1.2 + 0.01), past.a), fresh, 1.0 / frames);
  output2[id.xy] = float2(lerp(past_about.SampleLevel(smooth_clamp, was.xy * past_scale, 0).x, seen, max(1.0 / frames, 0.2)), frames);
}

[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void soften_mirror(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const float4 g = guide[id.xy], middle = light[id.xy];
  const float2 m2 = about[id.xy];
  output[id.xy] = middle;
  output2[id.xy] = m2;
  if (g.w <= 0 || m2.x <= 0) return;
  const float3 p = HalfPosition(id.xy, g.w);
  const float tolerance = 0.3 + 0.002 * g.w;
  float4 sum = middle * 4.0;
  float weight = 4.0;
  [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x) {
      if (!x && !y) continue;
      const int2 at = int2(id.xy) + int2(x, y) * int(step_size);
      if (any(at < 0) || any(at >= int2(ray_size))) continue;
      const float4 o = guide[at], c = light[at];
      if (o.w <= 0 || about[at].x <= 0) continue;
      const float k = (x && y ? 1.0 : 2.0) * SameSurface(g, p, o, HalfPosition(at, o.w), tolerance) *
                      exp(-abs(c.a - middle.a) / (0.3 * min(c.a, middle.a) + 5.0)) * saturate(middle.a / (4.0 * step_size));
      sum += c * k;
      weight += k;
    }
  output[id.xy] = sum / weight;
}

[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void gather(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const float4 g = guide[id.xy], fresh = light[id.xy];
  const float around = about[id.xy].x;
  output2[id.xy] = float2(around, 1);
  output[id.xy] = fresh;
  if (g.w <= 0 || !has_past) return;
  const float3 p = HalfPosition(id.xy, g.w) + travel;
  const float3 was = Project(before, p);
  if (was.z < 1.0 || any(was.xy < 0.0) || any(was.xy > 1.0)) return;
  float4 past;
  float frames;
  if (!Past(was, g, past, frames)) return;
  frames = min(frames + 1.0, 32.0);
  output[id.xy] = lerp(past, fresh, 1.0 / frames);
  output2[id.xy] = float2(around, frames);
}

[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void soften(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const float4 g = guide[id.xy], middle = light[id.xy];
  const float2 m2 = about[id.xy];
  output[id.xy] = middle;
  output2[id.xy] = m2;
  if (g.w <= 0) return;
  const float3 p = HalfPosition(id.xy, g.w);
  const float tolerance = 0.3 + 0.004 * g.w;
  // The more frames a cell has gathered, the more it counts, for itself and for its neighbours.
  const float own = 4.0 * clamp(m2.y / 8.0, 0.15, 1.0);
  float4 sum = middle * own;
  float bright = m2.x * own, weight = own, flat = 4.0;
  [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x) {
      if (!x && !y) continue;
      const int2 at = int2(id.xy) + int2(x, y) * int(step_size);
      if (any(at < 0) || any(at >= int2(ray_size))) continue;
      const float4 o = guide[at];
      if (o.w <= 0) continue;
      const float same = (x && y ? 1.0 : 2.0) * SameSurface(g, p, o, HalfPosition(at, o.w), tolerance);
      const float2 there = about[at];
      const float k = same * clamp(there.y / 8.0, 0.15, 1.0);
      sum += light[at] * k;
      bright += there.x * k;
      weight += k;
      flat += same;
    }
  if (flat < 6.0) {  // hardly anything flat around: what is as far away has to do
    [unroll] for (int v = -1; v <= 1; ++v)
      [unroll] for (int u = -1; u <= 1; ++u) {
        if (!u && !v) continue;
        const int2 at = int2(id.xy) + int2(u, v) * int(step_size);
        if (any(at < 0) || any(at >= int2(ray_size))) continue;
        const float4 o = guide[at];
        if (o.w <= 0) continue;
        const float k = 2.0 * exp(-abs(o.w - g.w) / (0.5 + 0.004 * g.w)) * saturate(dot(o.xyz, g.xyz) + 0.3) * clamp(about[at].y / 8.0, 0.15, 1.0);
        sum += light[at] * k;
        bright += about[at].x * k;
        weight += k;
      }
  }
  output[id.xy] = sum / weight;
  output2[id.xy] = float2(bright / weight, m2.y);
}

// The picture that was drawn in a very weak even light, taken apart: the colour of a surface, or what it gives off itself.
void TakeApart(uint2 at, bool unlit, out float3 colour, out float3 glow) {
  float3 drawn = picture[at].rgb;
  const float3 own = min(apart[at].rgb, drawn);
  drawn -= own;
  const float3 scaled = drawn / kEven;
  const bool glows = unlit || max(scaled.r, max(scaled.g, scaled.b)) > kBrightest;
  colour = unlit ? 0.0 : glows ? 0.2 : scaled;
  glow = own + (glows ? drawn : 0.0);
  const float3 painted = lit[at];  // see bumps
  const uint is = uint(finished[at].a * 3.0 + 0.5);
  if (is == 3 && painted.g > 0.0) {
    colour = painted * kPainted;
    glow = own + drawn;
  } else if (!(is & 1) && painted.g > 0.0) {
    colour /= painted.g;
  }
}
// Many surfaces are painted brighter than white. No surface sends on more light than it gets.
float3 Bounded(float3 colour) { return colour * min(1.0, 0.55 / max(max(colour.r, max(colour.g, colour.b)), 1e-4)); }

// The denoiser gives light back as brightness and two differences of colour (YCoCg).
float3 Smoothed(float3 c) { return smoothed ? max(float3(c.x - c.z + c.y, c.x + c.z, c.x - c.z - c.y), 0.0) : c; }

// The light that each surface in the picture sends on, for the paths of the next frame.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void send_on(uint3 id : SV_DispatchThreadID) {
  const uint2 at = min(id.xy * 4 + 1, size - 1), corner = min(at / cell, ray_size - 1);
  output[id.xy] = 0;
  float3 colour, glow;
  TakeApart(at, uint(material[corner].w) & kUnlit, colour, glow);
  const float4 straight = direct_light[corner];  // and in its fourth part how bright what goes on of it is
  const float3 goes_on = smoothed ? Smoothed(light[corner].rgb) * past_light[corner].w
                                  : light[corner].rgb + straight.rgb * min(straight.a / max(Brightness(straight.rgb), 1e-4), 4.0);
  output[id.xy] = float4(min(Bounded(colour * Boost()) * goes_on + glow, 16.0), 1);
}

struct Corner { float4 at : SV_Position; };
[RootSignature(ROOT)]
Corner screen_vs(uint id : SV_VertexID) {
  Corner c;
  c.at = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
  return c;
}

struct Laid {
  float4 add : SV_Target0;
  float4 times : SV_Target1;
};

[RootSignature(ROOT)]
Laid lay_ps(Corner c) {
  Laid o;
  o.add = 0;
  o.times = 1;
  const uint2 at = uint2(c.at.xy);
  if (view == 1 || view == 2) {
    o.add = picture[at / 2];
    o.times = 0;
    return o;
  }
  const float2 whole = (at + 0.5) / (float2(ray_size) * cell);
  const float2 bend = glass_count ? bent.SampleLevel(smooth_clamp, whole, 0).xy : 0;
  const float d = depth_buffer[at];
  if (IsSky(d)) return o;
  const float w = ViewDepth(d);
  const float3 p = Position(at + 0.5, w);
  const int2 corner = int2(at / cell);
  float4 sum = 0;
  float3 image = 0;
  float4 straight = 0, way = 0;
  float3 across = 0;
  float bright = 0, weight = 0, seen = 0;
  [unroll] for (uint i = 0; i < 4; ++i) {
    const int2 h = min(corner + int2(i & 1, i >> 1) * int2(at % cell != 0), int2(ray_size) - 1);
    const float4 g = guide[h];
    const float k = g.w > 0 ? exp(-abs(dot(g.xyz, HalfPosition(h, g.w) - p)) / (0.2 + 0.002 * w)) + 1e-6 : 0;
    across += g.xyz * k;
    sum += light[h] * k;
    bright += about[h].x * k;
    straight += direct_light[h] * k;
    way += past_light[h] * k;  // with path tracing
    image += mirrored[h].rgb * gloss[h].x * k;
    seen += gloss[h].x * k;
    weight += k;
  }
  if (weight < 0.5) {  // none of them is on this surface: look further around for the one that is as far away
    [unroll] for (int y = -2; y <= 2; ++y)
      [unroll] for (int x = -2; x <= 2; ++x) {
        const int2 h = clamp(corner + int2(x, y), 0, int2(ray_size) - 1);
        const float4 g = guide[h];
        if (g.w <= 0) continue;
        const float k = exp(-abs(g.w - w) / (0.3 + 0.003 * w)) / (1.0 + x * x + y * y) + 1e-6;
        across += g.xyz * k;
        sum += light[h] * k;
        bright += about[h].x * k;
        straight += direct_light[h] * k;
        way += past_light[h] * k;
        image += mirrored[h].rgb * gloss[h].x * k;
        seen += gloss[h].x * k;
        weight += k;
      }
  }
  if (weight <= 0) return o;
  sum /= weight;
  bright /= weight;
  straight /= weight;
  sum.rgb = Smoothed(sum.rgb);
  if (smoothed) straight = 0;  // it is in the sum
  if (path) {
    const float4 bumpy = finished[at];
    const uint kind = uint(bumpy.a * 3.0 + 0.5);
    const bool unlit = kind == 1, moving = kind & 2;
    float3 colour, glow;
    TakeApart(at, unlit, colour, glow);
    float3 arrives = (smoothed ? sum.rgb : sum.rgb * bounce_strength * (moving ? 2.6 : 1.0) + straight.rgb * (moving ? 1.6 : 1.0)) + (moving ? 0.08 : 0.0);
    if (moving) arrives /= 1.0 + max(Brightness(arrives) - 0.4, 0.0) * 0.8;  // and a strong lamp does not burn them out
    const float3 bumpy_normal = normalize(bumpy.xyz * 2.0 - 1.0);
    // Where the light comes from on the whole, and how much of it: a bump that leans that way is brighter than the surface.
    const float all = weight * (Brightness(sum.rgb) * (smoothed ? 1.0 : bounce_strength) + Brightness(straight.rgb)), one_way = length(way.xyz);
    if (all > 1e-5 && one_way > 1e-5) {
      const float3 from = way.xyz / one_way;
      const float leans = saturate(dot(bumpy_normal, from)) / clamp(smoothed ? dot(normalize(across), from) : all / way.w, 0.2, 1.0);
      arrives *= lerp(1.0, min(leans, 2.5), saturate(one_way / all));
    }
    // Joints, edges and scratches shine less than polished stone.
    const float shine = 0.35 + 0.65 * saturate(Brightness(colour) * 2.0), flat = pow(saturate(dot(bumpy_normal, normalize(across))), 24.0);
    const float sees = min(seen / weight * mirror_strength, 0.6) * flat;
    image *= mirror_strength / weight * sees / max(seen / weight * mirror_strength, 1e-4);
    o.add = float4(colour * arrives * (1.0 - sees * 0.75) + image * shine * !unlit + glow, 0);
    o.times = 0;
    if (view == 21) o.add.rgb = unlit ? float3(0.3, 0, 0.3) : colour * 0.2;
    if (view == 22) o.add.rgb = arrives * 0.3;
    if (view == 23) o.add.rgb = straight.rgb * 0.3;
    if (view == 24) o.add.rgb = sum.rgb * 0.3;
    if (view == 25) o.add.rgb = image;
    return o;
  }
  // Never a perfect mirror: at least half of the surface itself stays.
  seen = seen / weight * mirror_strength;
  const float most = min(seen, 0.6) / max(seen, 1e-4);
  image *= mirror_strength / weight * most;
  seen = min(seen, 0.6) * 0.75;
  const float arrives = lerp(1.0, saturate(sum.a), occlusion_strength);
  // The bounced light meets the same colour the baked light met; four tenths is what an average surface sends back.
  // It shows in the shade; in the sun the picture is already near the end of its range.
  const float3 bounced = sum.rgb * (bounce_strength * 0.4 / ((bright + 0.004) * (1.0 + 7.0 * bright)));
  // Most of the mirrored light follows the pattern of the surface: joints and scratches shine less than polished stone.
  o.times = float4((min(arrives + bounced, 3.0) * straight.a + min(straight.rgb * glow_strength * 0.4 / (bright + 0.002), 20.0)) * (1.0 - seen) + min(image * 0.65 / (bright + 0.01), 1.5), 1);
  o.add = float4(image * 0.35 + straight.rgb * glow_strength * 0.02, 0);
  if (view == 11) { o.add = float4(straight.aaa * 0.5, 0); o.times = 0; }
  if (view == 12) { o.add = float4(straight.rgb * 0.4, 0); o.times = 0; }
  if (any(abs(bend * size) > 0.5)) {
    o.add.rgb += picture[uint2(clamp((at + 0.5) / size + bend, 0.0, 0.9999) * size)].rgb * o.times.rgb;
    o.times = 0;
  }
  if (view == 10) o.times = 0;
  if (view == 3) { o.add = float4(arrives.xxx * 0.5, 0); o.times = 0; }
  if (view == 4) { o.add = float4(bounced * 0.5, 0); o.times = 0; }
  if (view == 5) { o.add = float4(guide[corner].xyz * 0.25 + 0.25, 0); o.times = 0; }
  if (view == 13) { o.add = float4(Finished(c.at.xy / size), 0); o.times = 0; }
  if (view == 8) { o.add = float4(lit.SampleLevel(smooth_clamp, c.at.xy / size, 0), 0); o.times = 0; }
  if (view == 9) { o.add = bright; o.times = 0; }
  if (view == 7) {
    const uint2 place = Place(p, guide[corner].xyz), known = memory.Load2(place.x);
    o.add = known.x == place.y ? float4(UnpackLight(known.y), 0) : float4(0.3, 0, 0.3, 0);
    o.times = 0;
  }
  if (view == 14) { o.add = float4(material[corner].xyz * 0.25 + 0.25, 0); o.times = 0; }
  if (view == 6) { o.add = float4(o.times.rgb * 0.4, 0); o.times = 0; }
  return o;
}

// What glass and water mirror, over them once the game has drawn them.
[RootSignature(ROOT)]
Laid panes_ps(Corner c) {
  const uint number = uint(bent[uint2(c.at.xy) / cell].z);
  if (!number || !(drawn[(number - 1) >> 7 & 1][(number - 1) >> 5 & 3] >> ((number - 1) & 31) & 1)) discard;
  const float4 pane = panes.SampleLevel(smooth_clamp, c.at.xy / (float2(ray_size) * cell), 0);
  Laid o;
  o.add = float4(pane.rgb, 0);
  o.times = 1.0 - pane.a;
  if (view == 15) { o.add = float4(pane.rgb / max(pane.a, 0.01), 0); o.times = 0; }
  return o;
}
