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
  float unused;
  uint cell;          // pixels of the picture, each way, for one that is traced
  uint world;         // changes when everything that was remembered is worthless
  uint glow_count;    // corners of glowing triangles, behind the sprites
  uint samples;       // rays for each traced pixel
  uint glass_count;   // meshes of glass and water in sight
  float seconds;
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
static const uint kMoving = 1, kShiny = 2, kKnown = 4, kTextured = 8, kHoles = 16;
static const uint kSolid = 0x7F, kGlass = 0x80;  // instance masks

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
ByteAddressBuffer sparks : register(t0, space2);      // corners of glowing sprites
Texture2D<float3> after : register(t17);        // like lit, but of the last frame and with everything that was traced
Texture2D<float4> panes : register(t18);        // light that glass and water mirror, how much of it is seen
Texture2D<float4> bent : register(t19);         // where the light through them comes from, on the screen, and their number
Texture2D<float4> textures[] : register(t0, space1);
RWByteAddressBuffer lamps : register(u4);      // what shines: count, then place, size and light of each

SamplerState smooth_clamp : register(s0);
SamplerState tiled : register(s1);

#define ROOT                                                                                       \
  "CBV(b0), SRV(t0), SRV(t1), SRV(t2), UAV(u0), UAV(u1), RootConstants(num32BitConstants = 1, b1), " \
  "DescriptorTable(SRV(t3, numDescriptors = 17), UAV(u2, numDescriptors = 2), UAV(u3, space = 1, offset = 18)), SRV(t0, space = 2), UAV(u4), " \
  "DescriptorTable(SRV(t0, space = 1, numDescriptors = 4096, flags = DESCRIPTORS_VOLATILE)), CBV(b2), " \
  "StaticSampler(s0, filter = FILTER_MIN_MAG_LINEAR_MIP_POINT, addressU = TEXTURE_ADDRESS_CLAMP, addressV = TEXTURE_ADDRESS_CLAMP), " \
  "StaticSampler(s1, filter = FILTER_MIN_MAG_MIP_LINEAR)"

static const uint kPlaces = 1 << 19;

bool IsSky(float d) { return d - now.depth_a < now.depth_b * 1e-6; }
float ViewDepth(float d) { return now.depth_b / (d - now.depth_a); }
float2 Ndc(float2 pixel, float2 of) { return float2(pixel.x / of.x * 2.0 - 1.0, 1.0 - pixel.y / of.y * 2.0); }
float3 Direction(Camera c, float2 ndc) { return ndc.x * c.ray_x + ndc.y * c.ray_y + c.ray_0; }
float3 Position(float2 pixel, float w) { return now.eye + w * Direction(now, Ndc(pixel, size)); }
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
// A picture of bumps is blue all over.
bool IsBumps(float3 mean) {
  return mean.b > 0.65 && all(abs(mean.rg - 0.5) < 0.2) && mean.b > mean.r + 0.1;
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
  uint kind;
};
Hit Found(uint instance, uint primitive, float2 barycentrics, float3 from, float3 direction, float t) {
  const Instance i = instances[instance];
  const Triangle c = Corners(i, primitive);
  Hit h;
  h.p = from + t * direction;
  h.kind = i.kind;
  const float3 across = cross(c.b - c.a, c.c - c.a);
  h.n = normalize(across);
  if (dot(h.n, direction) > 0) h.n = -h.n;
  h.pattern = 1.0;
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
      break;
    }
  }
  return h;
}

// The normal of a surface with the bumps of its material.
float3 Bumpy(Instance i, uint primitive, float2 barycentrics, float3 n, float w) {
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
    const float2 bump = Texel(which, uv, max(log2(spread * texels.x * w * 2.0 * cell / size.x + 1e-3), 0.0)).rg * 2.0 - 1.0;
    const float3 along_u = normalize((e1 * v.y - e2 * u.y) / det), along_v = normalize((e2 * u.x - e1 * v.x) / det);
    const float3 out_n = normalize(n * sqrt(saturate(1.0 - dot(bump, bump))) + along_u * bump.x + along_v * bump.y);
    return dot(out_n, n) > 0.2 ? out_n : n;
  }
  return n;
}

// The light that leaves a surface towards the viewer: from the picture where it can be seen, else as it was seen last.
bool LightAt(Hit h, inout uint seed, out float3 colour) {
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
  if (hit && off < 0.01) tally.InterlockedAdd(64 + (q.CommittedInstanceID() & 8191) * 8 + (off < -0.01 ? 4 : 0), 1, unused);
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

// Normals from the depth buffer: of the two neighbours on each side the one on the same surface counts.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void surface(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const int2 at = min(id.xy * cell, size - 1);
  const float d = depth_buffer[at];
  if (IsSky(d)) {
    output[id.xy] = 0;
    return;
  }
  const float w = ViewDepth(d);
  const float3 p = Position(at + 0.5, w);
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
}

// Which mesh and material is under a pixel.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void look_up(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  const float4 g = guide[id.xy];
  output[id.xy] = float4(g.xyz, 0);
  if (g.w <= 0) return;
  const uint2 at = min(id.xy * cell, size - 1);
  RayDesc r;
  r.Origin = now.eye;
  r.Direction = Direction(now, Ndc(at + 0.5, size));
  r.TMin = g.w * 0.99 - 1.0;
  r.TMax = g.w * 1.01 + 1.0;
  RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
  q.TraceRayInline(scene, 0, kSolid, r);
  FOLLOW(q)
  if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return;
  const Instance i = instances[q.CommittedInstanceID()];
  output[id.xy] = float4(Bumpy(i, q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), g.xyz, g.w), kKnown | i.kind);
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
  const uint2 at = min(id.xy * cell, size - 1);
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
  const uint2 at = min(pixel * cell, size - 1);
  const float2 uv = (at + 0.5) / size;
  const float3 base = lit.SampleLevel(smooth_clamp, uv, 0);
  const float3 light_here = base + max(after.SampleLevel(smooth_clamp, uv, 0) - base, 0.0) * 0.4;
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
  const uint2 at = min(id.xy * cell, size - 1);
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

// Everything transparent that glowed in the last frame becomes lamps: fire, sparks, muzzle flashes, signs. A lamp is as
// bright as the picture got where it was drawn. Large ones are cut into pieces.
static const uint kLamps = 2048;

void AddLamp(float3 middle, float area, float dark) {
  const float3 at = Project(before, middle);
  if (at.z < 5.0 || any(at.xy < 0.0) || any(at.xy > 1.0)) return;
  const float3 all = Finished(at.xy), behind = lit.SampleLevel(smooth_clamp, at.xy, 0);
  const float3 light = all * saturate(1.0 - max(Brightness(behind) * 1.5, dark) / max(Brightness(all), 1e-3));
  if (Brightness(light) < 0.01) return;
  uint n;
  lamps.InterlockedAdd(0, 1, n);
  if (n >= kLamps) return;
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

// Shadows of the things the game casts shadows for, and the light of what glows.
[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void direct(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= ray_size)) return;
  output[id.xy] = float4(0, 0, 0, 1);
  output2[id.xy] = 0;
  const float4 g = guide[id.xy];
  if (g.w <= 0) return;
  const uint2 at = min(id.xy * cell, size - 1);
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

  // One of the lamps, chosen among a few by how much it matters here.
  const uint count = min(lamps.Load(0), kLamps);
  float3 shine = 0;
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
      RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
      q.TraceRayInline(scene, 0, kSolid, r);
      FOLLOW(q)
      if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        shine = chosen_light * (sum / tries * count / chosen_weight) * 0.45;
      // A wall right behind a glowing sheet gets no brighter than the sheet.
      shine /= 1.0 + Brightness(shine) * 0.5;
    }
  }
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
  const int2 at = int2(was.xy * size / cell);
  const float4 pg = past_guide[at];
  if (pg.w <= 0 || abs(pg.w - was.z) > 0.02 * was.z + 0.5 || dot(pg.xyz, g.xyz) < 0.7) return;
  // Flashes last a frame or two and shadows walk: the past only counts as far as the neighbourhood agrees with it.
  float4 mean = 0, square = 0;
  [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x) {
      const float4 c = light[clamp(int2(id.xy) + int2(x, y), 0, int2(ray_size) - 1)];
      mean += c / 25.0;
      square += c * c / 25.0;
    }
  const float4 spread = sqrt(max(square - mean * mean, 0.0)) * 0.6 + float4(0.002, 0.002, 0.002, 0.02);
  const float4 past = clamp(past_light.SampleLevel(smooth_clamp, was.xy * past_scale, 0), mean - spread, mean + spread);
  const float frames = min(past_about[at].y + 1.0, 12.0);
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
  const uint2 at = min(id.xy * cell, size - 1);
  const float3 p = Position(at + 0.5, g.w), towards = normalize(p - now.eye);
  // Seen from far away the bumps are smaller than a pixel.
  const float3 n = normalize(lerp(g.xyz, m.xyz, 0.6 * saturate(1500.0 / g.w)));
  const bool shiny = kind & kShiny;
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
    sum += float4(min(colour, 6.0), t);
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
  const float2 at = was.xy * size / cell - 0.5 / cell;  // a traced pixel stands at the first of its cell
  const int2 corner = int2(floor(at));
  const float2 f = at - corner;
  float4 sum = 0;
  float frames = 0, weight = 0;
  [unroll] for (uint i = 0; i < 4; ++i) {
    const int2 o = int2(i & 1, i >> 1), c = corner + o;
    if (any(c < 0) || any(c >= int2(ray_size))) continue;
    const float4 pg = past_guide[c];
    if (pg.w <= 0 || abs(pg.w - was.z) > 0.02 * was.z + 0.5 || dot(pg.xyz, g.xyz) < 0.7) continue;
    const float k = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y) + 1e-4;
    sum += past_light[c] * k;
    frames += past_about[c].y * k;
    weight += k;
  }
  if (weight < 0.01) return;
  frames = min(frames / weight + 1.0, 32.0);
  output[id.xy] = lerp(sum / weight, fresh, 1.0 / frames);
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
  float4 sum = middle * 4.0;
  float bright = m2.x * 4.0, weight = 4.0;
  [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x) {
      if (!x && !y) continue;
      const int2 at = int2(id.xy) + int2(x, y) * int(step_size);
      if (any(at < 0) || any(at >= int2(ray_size))) continue;
      const float4 o = guide[at];
      if (o.w <= 0) continue;
      const float k = (x && y ? 1.0 : 2.0) * SameSurface(g, p, o, HalfPosition(at, o.w), tolerance);
      sum += light[at] * k;
      bright += about[at].x * k;
      weight += k;
    }
  output[id.xy] = sum / weight;
  output2[id.xy] = float2(bright / weight, m2.y);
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
  float4 straight = 0;
  float bright = 0, weight = 0, seen = 0;
  [unroll] for (uint i = 0; i < 4; ++i) {
    const int2 h = min(corner + int2(i & 1, i >> 1) * int2(at % cell != 0), int2(ray_size) - 1);
    const float4 g = guide[h];
    const float k = g.w > 0 ? exp(-abs(dot(g.xyz, HalfPosition(h, g.w) - p)) / (0.2 + 0.002 * w)) + 1e-4 : 0;
    sum += light[h] * k;
    bright += about[h].x * k;
    straight += direct_light[h] * k;
    image += mirrored[h].rgb * gloss[h].x * k;
    seen += gloss[h].x * k;
    weight += k;
  }
  if (weight <= 0) return o;
  sum /= weight;
  bright /= weight;
  straight /= weight;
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
