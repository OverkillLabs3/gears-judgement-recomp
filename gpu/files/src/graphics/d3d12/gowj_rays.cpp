// Ray traced light. See gowj_rays.h.
#include <rex/graphics/d3d12/gowj_rays.h>

#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <array>

#include <xxhash.h>

#include <rex/cvar.h>
#include <rex/graphics/d3d12/command_processor.h>
#include <rex/graphics/d3d12/deferred_command_list.h>
#include <rex/graphics/d3d12/gowj_denoise.h>
#include <rex/graphics/d3d12/gowj_motion.h>
#include <rex/graphics/d3d12/gowj_path.h>
#include <rex/graphics/d3d12/gowj_temporal.h>
#include <rex/graphics/register_file.h>
#include <rex/logging.h>

#include "gowj_rays_shaders.h"

REXCVAR_DEFINE_BOOL(gowj_ray_tracing, false, "gfx", "Ray traced light (needs a card with DirectX Raytracing 1.1)");
REXCVAR_DEFINE_STRING(gowj_ray_quality, "high", "gfx", "Ray tracing quality: low, high, ultra (several paths of several bounces), or path (all light traced, none baked)").allowed({"low", "high", "ultra", "path"});
REXCVAR_DEFINE_STRING(gowj_ray_denoiser, "nrd", "gfx", "What smooths the light of path tracing: nrd (every card) or own").allowed({"nrd", "own"});
REXCVAR_DEFINE_DOUBLE(gowj_ray_strength, 1.0, "gfx", "How strongly bounced light, reflections and fire show, 0.25 to 2").range(0.25, 2.0);
REXCVAR_DEFINE_STRING(gowj_ray_status, "", "gfx", "What ray tracing is doing (set by the renderer)");
REXCVAR_DEFINE_DOUBLE(gowj_ray_reach, 220.0, "gfx", "How far away a thing can shade a surface or colour it, in units of the game");
REXCVAR_DEFINE_DOUBLE(gowj_ray_occlusion, 1.0, "gfx", "Strength of the ray traced ambient occlusion");
REXCVAR_DEFINE_DOUBLE(gowj_ray_reflections, 1.0, "gfx", "Strength of the ray traced reflections (0: none)");
REXCVAR_DEFINE_DOUBLE(gowj_ray_shadows, 1.0, "gfx", "Strength of the ray traced shadows (0: the game's own)");
REXCVAR_DEFINE_DOUBLE(gowj_ray_glass, 1.0, "gfx", "Traced reflection and refraction of glass and water (0: none)");
REXCVAR_DEFINE_DOUBLE(gowj_ray_glow, 1.0, "gfx", "Strength of the light of fire, explosions and muzzle flashes (0: none)");
REXCVAR_DEFINE_DOUBLE(gowj_ray_bounce, 1.0, "gfx", "Strength of the ray traced bounced light");
#ifdef GOWJ_DEV_TOOLS
REXCVAR_DEFINE_INT32(gowj_rays_view, 0, "gfx", "1: match with the depth, 2: meshes, 3: occlusion, 4: bounce, 5: normals, 6: all light, 7: memory, 10: reflections, 11: shadows, 12: glow");
#endif

namespace rex::graphics::d3d12::gowj {
namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kStride = 12, kTexturedStride = 20;  // of a corner: place, place in the texture
constexpr uint64_t kStandingPositions = 144ull << 20;  // meshes that stand still
constexpr uint64_t kMovingPositions = 32ull << 20;    // of one frame
constexpr uint64_t kStandingTrees = 224ull << 20;
constexpr uint64_t kMovingTrees = 64ull << 20;
constexpr uint64_t kScratch = 48ull << 20;
constexpr uint32_t kMaxInstances = 16384;
constexpr uint32_t kTallyBytes = 64 + kMaxInstances * 8;
constexpr uint32_t kMaxDraws = 2048;  // recorded per frame
constexpr uint32_t kZeroBytes = 256 << 10;
// What stands in the level, from its files.
constexpr uint64_t kLevelCorners = 128ull << 20, kLevelTrees = 224ull << 20;
constexpr uint32_t kMaxPlaced = 65536, kLevelTriangles = 40000;  // the second: built in one frame
constexpr uint32_t kSparkVertices = 16384, kGlowVertices = 49152, kSparkDraws = 256;
constexpr uint32_t kSlots = 6;        // frames whose uploads may still be in use
constexpr uint32_t kStandstill = 3;   // frames a mesh that was elsewhere before has to stay before it is kept
constexpr uint32_t kKeptPerFrame = 32, kKeptVertices = 150000;  // so that a new room does not cost a whole frame
constexpr uint32_t kFirstPlaceRow = 7, kPlaceRows = 7;  // c7..c13 put a mesh into the world
constexpr uint32_t kRead = 18, kWritten = 3, kTableSize = kRead + kWritten, kTables = 48;
constexpr uint32_t kTextures = 4096;  // of materials, behind the tables in the descriptor heap
constexpr uint32_t kSoftenings = 5;
constexpr uint64_t kMemoryBytes = 8ull << 19;

struct Camera {
  float eye[3], depth_a;
  float ray_x[3], depth_b;
  float ray_y[3], pad0;
  float ray_0[3], pad1;
  float clip[3][4];
};

constexpr uint32_t kMaxShadows = 16;
struct Shadow {
  float light[3], is_place;
  float middle[3], size;
  float dark;
  uint32_t casters, pad[2];
};

struct Constants {
  Camera now, before;
  float travel[3];
  uint32_t frame;
  float origin[3];
  uint32_t view;
  uint32_t size[2], ray_size[2];
  float reach, occlusion_strength, bounce_strength;
  uint32_t has_past;
  float mirror_strength;
  float shadow_strength, glow_strength;
  uint32_t shadow_count, spark_count;
  uint32_t path;
  uint32_t cell, world;
  uint32_t glow_count, samples, glass_count;
  float seconds;
  uint32_t smoothed;
  float shaken[2];
  uint32_t moves;
  Shadow shadows[kMaxShadows];
};
static_assert(sizeof(Constants) % 16 == 0 && sizeof(Constants) < 4096);

struct Instance {
  uint32_t first, kind, textures, channel;
};
enum Kind : uint32_t { kMoves = 1, kShines = 2, kTextured = 8, kHoles = 16, kIsGlass = 32, kUnlit = 64, kTwoSided = 128, kFromFile = 256, kPerson = 512, kBlank = 1024, kHeldLamp = 2048 };

// Hands out pieces of a buffer.
class Space {
 public:
  void Reset(uint64_t size) {
    free_.clear();
    free_[0] = size;
  }
  uint64_t Take(uint64_t size, uint64_t step) {
    size = (size + step - 1) / step * step;
    for (auto it = free_.begin(); it != free_.end(); ++it) {
      if (it->second < size) continue;
      const uint64_t at = it->first, left = it->second - size;
      free_.erase(it);
      if (left) free_[at + size] = left;
      return at;
    }
    return UINT64_MAX;
  }
  void Give(uint64_t at, uint64_t size, uint64_t step) {
    size = (size + step - 1) / step * step;
    auto next = free_.lower_bound(at);
    if (next != free_.end() && at + size == next->first) {
      size += next->second;
      next = free_.erase(next);
    }
    if (next != free_.begin()) {
      auto before = std::prev(next);
      if (before->first + before->second == at) {
        before->second += size;
        return;
      }
    }
    free_[at] = size;
  }

 private:
  std::map<uint64_t, uint64_t> free_;
};

struct Mesh {
  uint64_t who = 0;  // of a character, see Who
  uint64_t key = 0, serial = 0;
  float place[kPlaceRows][4] = {};
  float origin[3] = {};
  uint32_t vertices = 0;
  uint32_t first_seen = 0, last_seen = 0, seen_before = 0;
  bool kept = false;
  uint32_t sides = 0;  // instance flags
  uint32_t kind = 0, channel = 0;
  uint32_t pane = 0, pane_frame = 0;  // its number among the glass of a frame
  uint32_t clean = 0, glow_drawn = 0;  // how often it was drawn apart and gave off nothing, and when last
  bool glows = false;
  uint32_t order = 0;                 // when it was drawn in the last one
  ComPtr<ID3D12Resource> textures[2];
  uint64_t positions = 0, tree = 0, tree_size = 0;
};

// A character that got its colour from a draw of its own, see RaysHasColour.
struct Coloured {
  uint32_t indices;
  float place[3];
};

struct Build {
  uint64_t positions;  // in the buffer
  uint32_t vertices, stride;
  D3D12_GPU_VIRTUAL_ADDRESS tree;
  uint64_t scratch;
  bool moving, level;
};

struct Recording {
  ID3D12PipelineState* stream = nullptr;
  ID3D12PipelineState* restore = nullptr;
  uint32_t parameter = 0;
  D3D12_GPU_VIRTUAL_ADDRESS constants = 0, replaced = 0;
  D3D12_STREAM_OUTPUT_BUFFER_VIEW view = {};
  uint32_t count = 0;
  bool indexed = false, points = false;
};

// Everything one frame records; it lives until its commands are done.
struct Frame {
  std::vector<std::unique_ptr<Recording>> recordings;
  std::vector<Build> builds;
  struct Copy {
    ComPtr<ID3D12Resource> from;
    ID3D12Resource* to;
    uint64_t at, bytes;
  };
  std::vector<Copy> copies;
  uint32_t instances = 0, slot = 0;
  Constants constants = {};
  uint32_t current = 0;
  std::vector<ComPtr<ID3D12Resource>> retired;  // the pictures of another size
  ComPtr<ID3D12Resource> depth, finished, level;
  bool sparks_open = false, apart_open = false;
  RayTarget target;
  bool trace = false, elsewhere = false;
  std::shared_ptr<Denoiser> denoiser;
  MotionPass* moving = nullptr;
  uint32_t tables = 0;
  uint64_t submission = 0;
};

struct {
  bool tried = false, ok = false;
  ComPtr<ID3D12Device5> device;
  ComPtr<ID3D12Resource> positions, counters, zeros, standing, moving, scratch, scene, upload, tally, tally_read;
  uint8_t* mapped = nullptr;
  uint64_t slot_submission[kSlots] = {};
  struct Shown {
    uint64_t key, serial;
    bool apart;  // it was drawn once more, for what it gives off itself
  };
  std::vector<Shown> slot_meshes[kSlots];  // the first instances
  Mesh* noted = nullptr;                   // the mesh of the last draw
  ComPtr<ID3D12RootSignature> root;
  std::unordered_map<std::string, ComPtr<ID3D12PipelineState>> passes;
  ComPtr<ID3D12DescriptorHeap> heap;
  UINT step = 0;
  uint32_t table = 0;
  // Pictures of the frame at the size of the game's: two of each that is needed again in the next one.
  ComPtr<ID3D12Resource> guide[2], light[2], about[2], soft[2], soft_about[2], raw, raw_about, lit, shown, memory;
  ComPtr<ID3D12Resource> mirror[2], gloss[2], soft_mirror, soft_gloss, direct[2], direct_about[2], soft_direct, soft_direct_about, material, after, sent, panes, bent, copy;
  ComPtr<ID3D12Resource> way[2], way_about[2], raw_way, soft_way[2], soft_way_about[2], bumpy, painted;  // of path tracing
  std::shared_ptr<Denoiser> denoiser;  // and what it is told
  ComPtr<ID3D12Resource> told_normal, told_depth, moved;
  bool denoiser_failed = false;
  uint32_t width = 0, height = 0, cell = 0;
  uint32_t past = 0;         // which of the two is the last frame's
  uint32_t past_number = 0;  // the frame it is from

  Space standing_positions, standing_trees;
  std::unordered_multimap<uint64_t, std::unique_ptr<Mesh>> meshes;
  // The textures of materials that are bound to the shaders, by their place in the heap.
  struct Bound {
    ComPtr<ID3D12Resource> texture;
    uint64_t last_used = 0;
  };
  std::vector<Bound> bound = std::vector<Bound>(kTextures);
  std::unordered_map<ID3D12Resource*, uint32_t> bound_at;
  uint32_t next_bound = 1;
  std::vector<std::pair<Mesh, uint32_t>> now;  // moving things of this frame: where their triangles are, their tree
  std::unique_ptr<Frame> frame;
  std::vector<std::unique_ptr<Frame>> frames;
  uint64_t used_positions = 0, used_trees = 0, used_scratch = 0;
  uint32_t number = 1;
  uint64_t serial = 0;
  uint32_t last_usual = 0;
  uint32_t world = 1, empty_frames = 0;
  float last_origin[3] = {};
  bool done = false, open = false;
  // Glowing sprites of the last frame.
  ComPtr<ID3D12Resource> sparks, spark_counters, lamps, finished;
  // What moving things give off by themselves, for path tracing.
  ComPtr<ID3D12Resource> apart;
  ComPtr<ID3D12DescriptorHeap> apart_view;
  DXGI_FORMAT apart_format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  bool apart_open = false;
  // The lamps of the level, for path tracing.
  ComPtr<ID3D12Resource> level;
  // Everything that stands in the level.
  ComPtr<ID3D12Resource> level_corners, level_trees, level_placed;
  struct Thing {
    uint64_t corners, tree;
    uint32_t vertices;
    bool two_sided, built;
  };
  struct Stand {
    uint32_t thing;
    float rows[3][4], middle[3], radius;
    bool gone;
  };
  std::vector<Thing> things;
  std::vector<Stand> stands;
  std::vector<uint32_t> near_stands;
  float near_origin[3] = {};
  bool near_stale = false;
  uint64_t used_corners = 0, used_level_trees = 0;
  size_t next_thing = 0;
  std::vector<uint32_t> slot_stands[kSlots];
  uint32_t slot_first_stand[kSlots] = {};
  uint32_t last_path = 0;
  float sky_origin[3] = {};  // where the sky was looked for
  uint32_t sky_world = 0;
  bool sparks_open = false;
  uint32_t glow_vertices = 0;
  uint32_t spark_vertices = 0, spark_draws = 0;
  std::vector<std::unique_ptr<Recording>> spark_recordings;
  // Shadows of this frame.
  std::vector<Shadow> shadows, last_shadows;
  std::vector<Coloured> coloured, coloured_last;  // in this frame and in the one before
  std::vector<std::pair<uint32_t, uint32_t>> casters;  // vertex buffer, number of the shadow it belongs to
  // Glass and water of this frame that were drawn and wait for what they mirror.
  uint32_t drawn[8] = {}, laid[8] = {}, expected[8] = {}, panes_drawn = 0;
  bool pane_waits = false;
  struct Overlay {
    RayTarget target;
    Frame* frame;
    D3D12_GPU_VIRTUAL_ADDRESS constants;
  };
  std::vector<std::unique_ptr<Overlay>> overlays[4];
  uint32_t overlay_ring = 0, overlays_laid = 0;
  uint32_t last_casters = 0;
  uint32_t kept_now = 0, kept_vertices = 0;
  double note_ms = 0, trace_ms = 0, record_ms = 0, gpu_ms = 0;  // development
  size_t moving_last = 0;
  uint32_t dropped = 0, waiting = 0, gone = 0;
} s;

// Stream output pipelines are made on their own thread: a mesh joins the traced scene a moment later instead of
// holding up the picture.
struct Streams {
  struct Wanted {
    const void* code;
    size_t size;
    ID3D12RootSignature* root;
    uint32_t shape;
  };
  std::mutex mutex;
  std::condition_variable wake;
  std::deque<Wanted> wanted;
  std::unordered_map<const void*, ComPtr<ID3D12PipelineState>> ready[2 + 2 * 16];
  bool started = false;

  // Null: not ready. The second value tells whether it can still become ready.
  // shape: 0 triangles, 1 points, else triangles with the texture coordinate (shape - 2) / 2, its first or last half.
  std::pair<ID3D12PipelineState*, bool> Get(const MotionDraw& draw, uint32_t shape = 0) {
    std::lock_guard lock(mutex);
    auto [it, added] = ready[shape].try_emplace(draw.vs_binary);
    if (added) {
      wanted.push_back({draw.vs_binary, draw.vs_binary_size, draw.root_signature, shape});
      if (!started) {
        started = true;
        std::thread([this] { Work(); }).detach();
      }
      wake.notify_one();
    }
    return {it->second.Get(), !it->second};
  }

  void Work() {
    for (;;) {
      Wanted w;
      {
        std::unique_lock lock(mutex);
        wake.wait(lock, [this] { return !wanted.empty(); });
        w = wanted.front();
        wanted.pop_front();
      }
      const D3D12_SO_DECLARATION_ENTRY entries[2] = {{0, "SV_Position", 0, 0, 3, 0},
                                                     {0, "TEXCOORD", (w.shape - 2) / 2, BYTE((w.shape & 1) * 2), 2, 0}};
      const UINT count = w.shape >= 2 ? 2 : 1, stride = w.shape >= 2 ? kTexturedStride : kStride;
      D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
      d.pRootSignature = w.root;
      d.VS = {w.code, w.size};
      d.StreamOutput = {entries, count, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
      d.SampleMask = UINT_MAX;
      d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
      d.PrimitiveTopologyType = w.shape == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      d.SampleDesc.Count = 1;
      ComPtr<ID3D12PipelineState> made;
      const HRESULT hr = s.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&made));
      if (FAILED(hr)) REXGPU_WARN("GOWJ rays: no stream output for a shader (0x{:08X})", uint32_t(hr));
      std::lock_guard lock(mutex);
      ready[w.shape][w.code] = std::move(made);
    }
  }
};
Streams& streams = *new Streams;  // its thread outlives everything

bool MakeBuffer(uint64_t bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, bool writable, ComPtr<ID3D12Resource>& out) {
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = heap;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = bytes;
  d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  if (writable) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  return SUCCEEDED(s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&out)));
}

ComPtr<ID3D12Resource> MakePicture(uint32_t w, uint32_t h, DXGI_FORMAT format) {
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = d.MipLevels = 1;
  d.Format = format;
  d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> r;
  s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                    IID_PPV_ARGS(&r));
  return r;
}

// How far each pixel of what moves by itself went, drawn by gowj_motion.cpp.
ComPtr<ID3D12Resource> MakeMoved(uint32_t w, uint32_t h) {
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = d.MipLevels = 1;
  d.Format = DXGI_FORMAT_R16G16_FLOAT;
  d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  const D3D12_CLEAR_VALUE none = {d.Format, {kMotionNone, kMotionNone, 0, 0}};
  ComPtr<ID3D12Resource> r;
  s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &none,
                                    IID_PPV_ARGS(&r));
  return r;
}

constexpr uint64_t kSlotBytes = kMaxInstances * (sizeof(D3D12_RAYTRACING_INSTANCE_DESC) + sizeof(Instance)) + 4096;
uint64_t DescsAt(uint32_t slot) { return slot * kSlotBytes; }
uint64_t InstancesAt(uint32_t slot) { return DescsAt(slot) + kMaxInstances * sizeof(D3D12_RAYTRACING_INSTANCE_DESC); }
uint64_t ConstantsAt(uint32_t slot) { return InstancesAt(slot) + kMaxInstances * sizeof(Instance); }

D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS TreeOf(uint64_t positions, uint32_t vertices, uint32_t stride, bool moving,
                                                            D3D12_RAYTRACING_GEOMETRY_DESC& g, bool level = false) {
  g = {};
  g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
  g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
  g.Triangles.VertexCount = vertices;
  g.Triangles.VertexBuffer = {(level ? s.level_corners : s.positions)->GetGPUVirtualAddress() + positions, stride};
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = {};
  in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  in.Flags = moving ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD
                    : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
  in.NumDescs = 1;
  in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  in.pGeometryDescs = &g;
  return in;
}

D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS Scene(uint32_t slot, uint32_t instances) {
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = {};
  in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
  in.NumDescs = instances;
  in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  in.InstanceDescs = s.upload->GetGPUVirtualAddress() + DescsAt(slot);
  return in;
}

// Asked at the first frame, so that the menu knows it before anybody switches ray tracing on.
bool Supported(D3D12CommandProcessor& cp) {
  static const bool supported = [&] {
    ID3D12Device* device = cp.GetD3D12Provider().GetDevice();
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options = {};
    D3D12_FEATURE_DATA_SHADER_MODEL model = {D3D_SHADER_MODEL_6_5};
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&s.device))) &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof options)) &&
        options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof model)) &&
        model.HighestShaderModel >= D3D_SHADER_MODEL_6_5)
      return true;
    REXGPU_WARN("GOWJ rays: this card or its driver has no DirectX Raytracing 1.1");
    rex::cvar::SetFlagByName("gowj_ray_status", "unsupported");
    return false;
  }();
  // The standard renderer keeps the picture in one buffer that only the console's own passes understand.
  static const bool fast = rex::cvar::GetFlagByName("gpu_native_surfaces") == "true";
  if (supported && !fast) {
    static bool told = false;
    if (!told) rex::cvar::SetFlagByName("gowj_ray_status", "renderer");
    told = true;
    return false;
  }
  return supported;
}

bool Init(D3D12CommandProcessor& cp) {
  if (s.tried) return s.ok;
  s.tried = true;
  if (!Supported(cp)) return false;
  if (FAILED(s.device->CreateRootSignature(0, g_rays_trace, sizeof g_rays_trace, IID_PPV_ARGS(&s.root)))) {
    REXGPU_WARN("GOWJ rays: no root signature");
    return false;
  }
  auto pass = [&](const char* name, const void* code, size_t size) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = s.root.Get();
    d.CS = {code, size};
    const HRESULT hr = s.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&s.passes[name]));
    if (FAILED(hr)) REXGPU_WARN("GOWJ rays: pass {} failed (0x{:08X})", name, uint32_t(hr));
    return SUCCEEDED(hr);
  };
#define PASS(name) pass(#name, g_rays_##name, sizeof g_rays_##name)
  if (!PASS(follow_paths) || !PASS(keep_fires) || !PASS(bumps) || !PASS(hand_over) || !PASS(find_sky) || !PASS(send_on) || !PASS(remember) || !PASS(verify) || !PASS(shrink) || !PASS(surface) || !PASS(trace) || !PASS(gather) || !PASS(soften) ||
      !PASS(glass) || !PASS(find_scale) || !PASS(find_lamps) || !PASS(direct) || !PASS(gather_direct) || !PASS(mirror) || !PASS(gather_mirror) || !PASS(soften_mirror)) return false;
#undef PASS

  s.standing_positions.Reset(kStandingPositions);
  s.standing_trees.Reset(kStandingTrees);
  if (!MakeBuffer(kStandingPositions + kMovingPositions, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, false, s.positions) ||
      !MakeBuffer(kMaxDraws * 8, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, false, s.counters) ||
      !MakeBuffer(kZeroBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false, s.zeros) ||
      !MakeBuffer(kStandingTrees, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true, s.standing) ||
      !MakeBuffer(kMovingTrees, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true, s.moving) ||
      !MakeBuffer(kMemoryBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true, s.memory) ||
      !MakeBuffer((kSparkVertices + kGlowVertices) * kStride, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, false, s.sparks) ||
      !MakeBuffer(kSparkDraws * 8, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, false, s.spark_counters) ||
      !MakeBuffer(16 + 2048 * 32 + 16 + 32 * 16 * 4 + 1024 * 64, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true, s.lamps) ||
      !MakeBuffer(kScratch, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true, s.scratch) ||
      !MakeBuffer(kSlotBytes * kSlots, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false, s.upload) ||
      !MakeBuffer(kTallyBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true, s.tally) ||
      !MakeBuffer(kTallyBytes * kSlots, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false, s.tally_read)) {
    REXGPU_WARN("GOWJ rays: not enough video memory");
    return false;
  }
  s.positions->SetName(L"rays positions");
  s.counters->SetName(L"rays counters");
  s.sparks->SetName(L"rays sparks");
  s.spark_counters->SetName(L"rays spark counters");
  s.memory->SetName(L"rays memory");
  void* zeros = nullptr;
  if (FAILED(s.zeros->Map(0, nullptr, &zeros)) || FAILED(s.upload->Map(0, nullptr, reinterpret_cast<void**>(&s.mapped)))) return false;
  std::memset(zeros, 0, kZeroBytes);
  s.zeros->Unmap(0, nullptr);

  const auto in = Scene(0, kMaxInstances);
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
  s.device->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
  if (!MakeBuffer(info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true, s.scene))
    return false;

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kTables * kTableSize + kTextures, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(s.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.heap)))) return false;
  s.step = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  s.ok = true;
  REXGPU_WARN("GOWJ rays: ready");
  return true;
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER t = {};
  t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  t.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  list->ResourceBarrier(1, &t);
}

void Written(ID3D12GraphicsCommandList* list, ID3D12Resource* r = nullptr) {
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  b.UAV.pResource = r;
  list->ResourceBarrier(1, &b);
}

void BeginStream(ID3D12GraphicsCommandList* list, void*) {
  Transition(list, s.counters.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  list->CopyBufferRegion(s.counters.Get(), 0, s.zeros.Get(), 0, kMaxDraws * 8);
  Transition(list, s.counters.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT);
  Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_STREAM_OUT);
}

void Record(ID3D12GraphicsCommandList* list, void* user) {
  const Recording& r = *static_cast<const Recording*>(user);
  list->SetPipelineState(r.stream);
  list->SetGraphicsRootConstantBufferView(r.parameter, r.replaced);
  list->SOSetTargets(0, 1, &r.view);
  if (r.points) list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  if (r.indexed)
    list->DrawIndexedInstanced(r.count, 1, 0, 0, 0);
  else
    list->DrawInstanced(r.count, 1, 0, 0);
  const D3D12_STREAM_OUTPUT_BUFFER_VIEW none = {};
  list->SOSetTargets(0, 1, &none);
  list->SetGraphicsRootConstantBufferView(r.parameter, r.constants);
  list->SetPipelineState(r.restore);
  if (r.points) list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ);
}

D3D12_GPU_DESCRIPTOR_HANDLE Table(uint32_t slot, uint32_t index, std::initializer_list<std::pair<ID3D12Resource*, DXGI_FORMAT>> read,
                                  std::initializer_list<std::pair<ID3D12Resource*, DXGI_FORMAT>> write) {
  const uint32_t first = (slot * kTables + index) * kTableSize;
  D3D12_CPU_DESCRIPTOR_HANDLE at = s.heap->GetCPUDescriptorHandleForHeapStart();
  at.ptr += size_t(first) * s.step;
  for (uint32_t i = 0; i < kRead; ++i, at.ptr += s.step) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    const auto* one = i < read.size() ? read.begin() + i : nullptr;
    d.Format = one ? one->second : DXGI_FORMAT_R8G8B8A8_UNORM;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    s.device->CreateShaderResourceView(one ? one->first : nullptr, &d, at);
  }
  for (uint32_t i = 0; i < kWritten; ++i, at.ptr += s.step) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
    const auto* one = i < write.size() ? write.begin() + i : nullptr;
    d.Format = one ? one->second : DXGI_FORMAT_R8G8B8A8_UNORM;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    s.device->CreateUnorderedAccessView(one ? one->first : nullptr, nullptr, &d, at);
  }
  D3D12_GPU_DESCRIPTOR_HANDLE out = s.heap->GetGPUDescriptorHandleForHeapStart();
  out.ptr += uint64_t(first) * s.step;
  return out;
}

#ifdef GOWJ_DEV_TOOLS
// GPU time of each pass, averaged and logged now and then.
struct {
  ComPtr<ID3D12QueryHeap> heap;
  ComPtr<ID3D12Resource> read;
  std::vector<const char*> names[kSlots];
  std::map<std::string, double> sum;
  uint32_t frames = 0;
} times;
constexpr uint32_t kTimes = 48;

void Clock(ID3D12GraphicsCommandList* list, uint32_t slot, const char* name) {
  auto& names = times.names[slot];
  if (!times.heap) {
    D3D12_QUERY_HEAP_DESC d = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kTimes * kSlots, 0};
    s.device->CreateQueryHeap(&d, IID_PPV_ARGS(&times.heap));
    MakeBuffer(kTimes * kSlots * 8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false, times.read);
  }
  if (names.size() >= kTimes) return;
  list->EndQuery(times.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * kTimes + uint32_t(names.size()));
  names.push_back(name);
}

void ReadClock(uint32_t slot, uint64_t frequency) {
  auto& names = times.names[slot];
  uint64_t* t = nullptr;
  if (names.size() > 1 && SUCCEEDED(times.read->Map(0, nullptr, reinterpret_cast<void**>(&t)))) {
    t += slot * kTimes;
    s.gpu_ms = double(t[names.size() - 1] - t[0]) * 1000.0 / double(frequency);
    for (size_t i = 1; i < names.size(); ++i) times.sum[names[i]] += double(t[i] - t[i - 1]) * 1000.0 / double(frequency);
    times.read->Unmap(0, nullptr);
    if (++times.frames == 120) {
      std::string text;
      double all = 0;
      for (const auto& [name, ms] : times.sum) {
        text += " " + name + " " + std::to_string(ms / 120).substr(0, 5);
        all += ms / 120;
      }
      REXGPU_WARN("RAYS ms {:.2f}:{}", all, text);
      times.sum.clear();
      times.frames = 0;
    }
  }
  names.clear();
}
#define CLOCK(name) Clock(list, f.slot, name)
#define MARK(name)                                                                        \
  do {                                                                                    \
    const std::wstring wide(name, name + std::strlen(name));                              \
    list->SetMarker(0, wide.c_str(), UINT((wide.size() + 1) * sizeof(wchar_t)));           \
  } while (0)
#else
#define CLOCK(name) (void)0
#define MARK(name) (void)0
#endif

void Trees(ID3D12GraphicsCommandList* list, const Frame& f) {
  ComPtr<ID3D12GraphicsCommandList4> list4;
  if (FAILED(list->QueryInterface(IID_PPV_ARGS(&list4)))) return;
  Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  Transition(list, s.counters.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COMMON);
  if (f.trace) CLOCK("start");
  for (const Frame::Copy& copy : f.copies) {
    Transition(list, copy.to, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(copy.to, copy.at, copy.from.Get(), 0, copy.bytes);
    Transition(list, copy.to, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
  }
  Written(list);  // the last frame's rays are done with the trees that are replaced
  uint64_t last = 0;
  for (const Build& b : f.builds) {
    if (b.scratch < last) Written(list, s.scratch.Get());
    last = b.scratch;
    D3D12_RAYTRACING_GEOMETRY_DESC g;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d = {};
    d.Inputs = TreeOf(b.positions, b.vertices, b.stride, b.moving, g, b.level);
    d.DestAccelerationStructureData = b.tree;
    d.ScratchAccelerationStructureData = s.scratch->GetGPUVirtualAddress() + b.scratch;
    list4->BuildRaytracingAccelerationStructure(&d, 0, nullptr);
  }
  if (!f.trace) return;
  Written(list);
  CLOCK("meshes");
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d = {};
  d.Inputs = Scene(f.slot, f.instances);
  d.DestAccelerationStructureData = s.scene->GetGPUVirtualAddress();
  d.ScratchAccelerationStructureData = s.scratch->GetGPUVirtualAddress();
  list4->BuildRaytracingAccelerationStructure(&d, 0, nullptr);
  Written(list);
  CLOCK("scene");
}

constexpr DXGI_FORMAT kLightFormat = DXGI_FORMAT_R16G16B16A16_FLOAT, kAboutFormat = DXGI_FORMAT_R16G16_FLOAT,
                      kLitFormat = DXGI_FORMAT_R11G11B10_FLOAT;
constexpr D3D12_RESOURCE_STATES kReadable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

// The pictures a pass reads, in the order of the shader's registers, and those it writes. All of them rest readable.
struct Views {
  ID3D12Resource *depth = nullptr, *picture = nullptr, *guide = nullptr, *past_guide = nullptr, *lit = nullptr, *light = nullptr,
                 *past_light = nullptr, *about = nullptr, *past_about = nullptr, *mirrored = nullptr, *gloss = nullptr, *direct = nullptr, *material = nullptr, *finished = nullptr, *after = nullptr, *panes = nullptr, *bent = nullptr, *apart = nullptr;
  DXGI_FORMAT picture_format = kLightFormat;
};

D3D12_GPU_DESCRIPTOR_HANDLE Bind(Frame& f, const Views& v, std::initializer_list<std::pair<ID3D12Resource*, DXGI_FORMAT>> write) {
  return Table(f.slot, f.tables++,
               {{v.depth, DXGI_FORMAT_R32_FLOAT}, {v.picture, v.picture_format}, {v.guide, kLightFormat}, {v.past_guide, kLightFormat}, {v.lit, kLitFormat},
                {v.light, kLightFormat}, {v.past_light, kLightFormat}, {v.about, kAboutFormat}, {v.past_about, kAboutFormat},
                {v.mirrored, kLightFormat}, {v.gloss, kAboutFormat}, {v.direct, kLightFormat}, {v.material, kLightFormat}, {v.finished, DXGI_FORMAT_R10G10B10A2_UNORM}, {v.after, kLitFormat},
                {v.panes, kLightFormat}, {v.bent, kLightFormat}, {v.apart, s.apart_format}},
               write);
}

void Pass(ID3D12GraphicsCommandList* list, Frame& f, const char* name, const Views& v,
          std::initializer_list<std::pair<ID3D12Resource*, DXGI_FORMAT>> write, uint32_t w, uint32_t h, uint32_t constant = 0) {
  MARK(name);
  for (const auto& [r, format] : write) Transition(list, r, kReadable, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  list->SetPipelineState(s.passes[name].Get());
  list->SetComputeRoot32BitConstant(6, constant, 0);
  list->SetComputeRootDescriptorTable(7, Bind(f, v, write));
  list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
  for (const auto& [r, format] : write) Transition(list, r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kReadable);
  CLOCK(name);
}

void Run(ID3D12GraphicsCommandList* list, void* user) {
  Frame& f = *static_cast<Frame*>(user);
  MARK("trees");
  Trees(list, f);
  MARK("lamps");
  if (f.trace) {
    const uint32_t w = f.constants.size[0], h = f.constants.size[1], hw = f.constants.ray_size[0], hh = f.constants.ray_size[1];
    const uint32_t view = f.constants.view;
    const D3D12_GPU_VIRTUAL_ADDRESS upload = s.upload->GetGPUVirtualAddress(), constants = upload + ConstantsAt(f.slot);
    if (f.moving) MotionRecordEarly(list, f.moving);
    ID3D12DescriptorHeap* heaps[] = {s.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    const auto start = [&] {
    list->SetComputeRootSignature(s.root.Get());
    list->SetComputeRootConstantBufferView(0, constants);
    list->SetComputeRootShaderResourceView(1, s.scene->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, s.positions->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(3, upload + InstancesAt(f.slot));
    list->SetComputeRootUnorderedAccessView(4, s.tally->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(8, s.positions->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(5, s.memory->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(12, (f.level ? f.level : s.zeros)->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(13, (s.level_corners ? s.level_corners : s.zeros)->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(14, (s.level_placed ? s.level_placed : s.zeros)->GetGPUVirtualAddress());
    D3D12_GPU_DESCRIPTOR_HANDLE textures = s.heap->GetGPUDescriptorHandleForHeapStart();
    textures.ptr += uint64_t(kSlots * kTables * kTableSize) * s.step;
    list->SetComputeRootDescriptorTable(10, textures);
    };
    start();
    const uint32_t c = f.current, p = 1 - c;
    Views v;
    if (f.apart_open) {
      Transition(list, s.apart.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kReadable);
      v.apart = s.apart.Get();
    }
    v.depth = f.depth.Get();
    const uint32_t grid = view ? 2 : 8;
    Pass(list, f, "verify", v, {{s.shown.Get(), kLightFormat}}, (w + grid - 1) / grid, (h + grid - 1) / grid);

    list->SetComputeRootUnorderedAccessView(9, s.lamps->GetGPUVirtualAddress());
    if (f.sparks_open) {
      Transition(list, s.sparks.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Transition(list, s.spark_counters.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COMMON);
    }
    if (f.sparks_open) list->SetComputeRootShaderResourceView(8, s.sparks->GetGPUVirtualAddress());
    v.lit = f.constants.path ? s.after.Get() : s.lit.Get();  // still the last frame's
    v.finished = f.finished.Get();
    v.after = s.after.Get();
    list->SetComputeRootDescriptorTable(7, Bind(f, v, {}));
    if (f.finished && f.constants.has_past) {
      list->SetPipelineState(s.passes["find_scale"].Get());
      list->Dispatch(1, 1, 1);
      Written(list, s.lamps.Get());
    }
    list->SetPipelineState(s.passes["find_lamps"].Get());
    list->SetComputeRoot32BitConstant(6, 0, 0);
    list->Dispatch(std::max(1u, (f.constants.spark_count / 4 + 63) / 64), 1, 1);
    Written(list, s.lamps.Get());
    if (f.constants.glow_count) {
      list->SetComputeRoot32BitConstant(6, kSparkVertices, 0);
      list->Dispatch((f.constants.glow_count / 3 + 63) / 64, 1, 1);
    }
    Written(list, s.lamps.Get());
    if (f.constants.path) {
      const auto fires = [&](uint32_t step, uint32_t groups) {
        list->SetPipelineState(s.passes["keep_fires"].Get());
        list->SetComputeRoot32BitConstant(6, step, 0);
        list->Dispatch(groups, 1, 1);
        Written(list, s.lamps.Get());
      };
      if (f.elsewhere) fires(3, 1024 / 64);
      fires(0, 2048 / 64);
      list->SetPipelineState(s.passes["keep_fires"].Get());
      fires(1, 1024 / 64);
      fires(2, 1024 / 64);
    }
    list->SetComputeRootShaderResourceView(8, s.positions->GetGPUVirtualAddress());  // the sprites of this frame come next
    if (f.sparks_open) Transition(list, s.sparks.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    v.lit = nullptr;

    Transition(list, f.target.color, D3D12_RESOURCE_STATE_RENDER_TARGET, kReadable);
    v.picture = f.target.color;
    v.picture_format = f.target.format;
    Pass(list, f, "shrink", v, {{s.lit.Get(), kLitFormat}}, (w + 3) / 4, (h + 3) / 4);
    Transition(list, f.target.color, kReadable, D3D12_RESOURCE_STATE_RENDER_TARGET);
    v.picture = nullptr;
    v.picture_format = kLightFormat;

    Pass(list, f, "surface", v, {{s.guide[c].Get(), kLightFormat}, {s.material.Get(), kLightFormat}}, hw, hh);
    v.guide = s.guide[c].Get();
    v.past_guide = s.guide[p].Get();
    v.lit = f.constants.path ? s.sent.Get() : s.lit.Get();
    v.material = s.material.Get();
    v.after = s.after.Get();
    if (f.constants.path) {
      list->SetPipelineState(s.passes["find_sky"].Get());
      list->SetComputeRoot32BitConstant(6, f.elsewhere, 0);
      list->SetComputeRootDescriptorTable(7, Bind(f, v, {}));
      list->Dispatch(1, 1, 1);
      Written(list, s.lamps.Get());
    }
    if (f.constants.path)
      Pass(list, f, "follow_paths", v, {{s.raw.Get(), kLightFormat}, {s.soft_direct.Get(), kLightFormat}, {s.raw_way.Get(), kLightFormat}}, hw, hh);
    else
      Pass(list, f, "trace", v, {{s.raw.Get(), kLightFormat}, {s.raw_about.Get(), kAboutFormat}}, hw, hh);
    Written(list, s.memory.Get());
    if (f.constants.glass_count) {
      Pass(list, f, "glass", v, {{s.panes.Get(), kLightFormat}, {s.bent.Get(), kLightFormat}}, hw, hh);
      v.panes = s.panes.Get();
      v.bent = s.bent.Get();
    }
    if (f.denoiser) {
      Views told = v;
      told.about = s.moved.Get();
      Pass(list, f, "hand_over", told, {{s.told_normal.Get(), DXGI_FORMAT_R10G10B10A2_UNORM}, {s.way[1].Get(), kLightFormat}, {s.told_depth.Get(), DXGI_FORMAT_R32_FLOAT}}, hw, hh);
      DenoiseFrame d = {};
      const auto camera = [](const Camera& from, DenoiseCamera& to) {
        std::memcpy(to.eye, from.eye, sizeof to.eye);
        std::memcpy(to.ray_x, from.ray_x, sizeof to.ray_x);
        std::memcpy(to.ray_y, from.ray_y, sizeof to.ray_y);
        std::memcpy(to.ray_0, from.ray_0, sizeof to.ray_0);
      };
      camera(f.constants.now, d.now);
      camera(f.constants.has_past ? f.constants.before : f.constants.now, d.before);
      if (f.constants.has_past) std::memcpy(d.travel, f.constants.travel, sizeof d.travel);
      d.forget = !f.constants.has_past;
      d.slot = f.slot;
      d.motion = s.way[1].Get();
      d.normal = s.told_normal.Get();
      d.depth = s.told_depth.Get();
      d.light = s.raw.Get();
      d.way = s.raw_way.Get();
      d.smooth_light = s.soft[0].Get();
      d.smooth_way = s.soft_way[0].Get();
      Denoise(list, *f.denoiser, d);
      list->SetDescriptorHeaps(1, heaps);
      start();
      list->SetComputeRootUnorderedAccessView(9, s.lamps->GetGPUVirtualAddress());
      CLOCK("denoise");
      v.light = s.soft[0].Get();
      v.about = s.raw_about.Get();
      v.direct = s.soft_direct.Get();
      Pass(list, f, "bumps", v, {{s.bumpy.Get(), DXGI_FORMAT_R10G10B10A2_UNORM}, {s.painted.Get(), kLitFormat}}, w, h);
    } else {
    v.light = s.raw.Get();
    v.about = s.raw_about.Get();
    v.past_light = s.light[p].Get();
    v.past_about = s.about[p].Get();
    Pass(list, f, "gather", v, {{s.light[c].Get(), kLightFormat}, {s.about[c].Get(), kAboutFormat}}, hw, hh);
    v.light = s.light[c].Get();
    v.about = s.about[c].Get();
    for (uint32_t i = 0; i < kSoftenings; ++i) {
      Pass(list, f, "soften", v, {{s.soft[i & 1].Get(), kLightFormat}, {s.soft_about[i & 1].Get(), kAboutFormat}}, hw, hh, 1u << i);
      v.light = s.soft[i & 1].Get();
      v.about = s.soft_about[i & 1].Get();
    }

    if (f.constants.path) {
      Views y = v;
      y.light = s.raw_way.Get();
      y.about = s.raw_about.Get();
      y.past_light = s.way[p].Get();
      y.past_about = s.way_about[p].Get();
      Pass(list, f, "gather", y, {{s.way[c].Get(), kLightFormat}, {s.way_about[c].Get(), kAboutFormat}}, hw, hh);
      y.light = s.way[c].Get();
      y.about = s.way_about[c].Get();
      for (uint32_t i = 0; i < kSoftenings; ++i) {
        Pass(list, f, "soften", y, {{s.soft_way[i & 1].Get(), kLightFormat}, {s.soft_way_about[i & 1].Get(), kAboutFormat}}, hw, hh, 1u << i);
        y.light = s.soft_way[i & 1].Get();
        y.about = s.soft_way_about[i & 1].Get();
      }
      Pass(list, f, "bumps", y, {{s.bumpy.Get(), DXGI_FORMAT_R10G10B10A2_UNORM}, {s.painted.Get(), kLitFormat}}, w, h);
    }

    Views m = v;
    m.light = m.about = m.past_light = m.past_about = nullptr;
    if (!f.constants.path) Pass(list, f, "direct", m, {{s.raw.Get(), kLightFormat}, {s.raw_about.Get(), kAboutFormat}}, hw, hh);
    m.light = f.constants.path ? s.soft_direct.Get() : s.raw.Get();
    m.about = s.raw_about.Get();
    m.past_light = s.direct[p].Get();
    m.past_about = s.direct_about[p].Get();
    Pass(list, f, "gather_direct", m, {{s.direct[c].Get(), kLightFormat}, {s.direct_about[c].Get(), kAboutFormat}}, hw, hh);
    m.light = s.direct[c].Get();
    m.about = s.direct_about[c].Get();
    ID3D12Resource* swap[2][2] = {{s.soft_direct.Get(), s.soft_direct_about.Get()}, {s.raw.Get(), s.raw_about.Get()}};
    for (uint32_t i = 0; i < 3; ++i) {
      Pass(list, f, "soften", m, {{swap[i & 1][0], kLightFormat}, {swap[i & 1][1], kAboutFormat}}, hw, hh, 1u << i);
      m.light = swap[i & 1][0];
      m.about = swap[i & 1][1];
    }
    v.direct = m.light;
    }
    Views m = v;
    m.light = m.about = m.past_light = m.past_about = nullptr;
    if (f.constants.mirror_strength > 0) {
      Pass(list, f, "mirror", m, {{s.raw.Get(), kLightFormat}, {s.raw_about.Get(), kAboutFormat}}, hw, hh);
      m.light = s.raw.Get();
      m.about = s.raw_about.Get();
      m.past_light = s.mirror[p].Get();
      m.past_about = s.gloss[p].Get();
      Pass(list, f, "gather_mirror", m, {{s.mirror[c].Get(), kLightFormat}, {s.gloss[c].Get(), kAboutFormat}}, hw, hh);
      m.light = s.mirror[c].Get();
      m.about = s.gloss[c].Get();
      Pass(list, f, "soften_mirror", m, {{s.raw.Get(), kLightFormat}, {s.raw_about.Get(), kAboutFormat}}, hw, hh, 1);
      m.light = s.raw.Get();
      m.about = s.raw_about.Get();
      Pass(list, f, "soften_mirror", m, {{s.soft_mirror.Get(), kLightFormat}, {s.soft_gloss.Get(), kAboutFormat}}, hw, hh, 2);
      v.mirrored = s.soft_mirror.Get();
      v.gloss = s.soft_gloss.Get();
    }

    v.picture = s.shown.Get();
    if ((f.constants.glass_count || f.constants.path) && view != 1 && view != 2) {
      Transition(list, f.target.color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      Transition(list, s.copy.Get(), kReadable, D3D12_RESOURCE_STATE_COPY_DEST);
      const D3D12_TEXTURE_COPY_LOCATION to = {s.copy.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, from = {f.target.color, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      const D3D12_BOX box = {0, 0, 0, w, h, 1};
      list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
      Transition(list, s.copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kReadable);
      Transition(list, f.target.color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      v.picture = s.copy.Get();
    }
    if (f.constants.path && view != 1 && view != 2) {
      v.lit = s.painted.Get();
      v.finished = s.bumpy.Get();
      if (f.denoiser) v.past_light = s.raw_way.Get();
      Pass(list, f, "send_on", v, {{s.sent.Get(), kLitFormat}}, (w + 3) / 4, (h + 3) / 4);
      v.past_light = s.soft_way[(kSoftenings - 1) & 1].Get();
      v.finished = s.bumpy.Get();
    }
    list->SetGraphicsRootSignature(s.root.Get());
    MARK("lay");
    list->SetPipelineState(s.passes["lay"].Get());
    list->SetGraphicsRootConstantBufferView(0, constants);
    list->SetGraphicsRootUnorderedAccessView(5, s.memory->GetGPUVirtualAddress());
    list->SetGraphicsRootDescriptorTable(7, Bind(f, v, {}));
    list->OMSetRenderTargets(1, &f.target.rtv, FALSE, nullptr);
    const D3D12_VIEWPORT vp = {0, 0, float(w), float(h), 0, 1};
    const D3D12_RECT rect = {0, 0, LONG(w), LONG(h)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    CLOCK("lay");
    // The picture with the traced light, for the next frame.
    Transition(list, f.target.color, D3D12_RESOURCE_STATE_RENDER_TARGET, kReadable);
    Views a;
    a.depth = v.depth;
    a.guide = v.guide;
    a.picture = f.target.color;
    a.picture_format = f.target.format;
    Pass(list, f, "shrink", a, {{s.after.Get(), kLitFormat}}, (w + 3) / 4, (h + 3) / 4);
    Transition(list, f.target.color, kReadable, D3D12_RESOURCE_STATE_RENDER_TARGET);
    a.picture = nullptr;
    a.picture_format = kLightFormat;
    a.lit = f.constants.path ? s.sent.Get() : s.lit.Get();
    a.after = s.after.Get();
    Pass(list, f, "remember", a, {}, (hw + 3) / 4, (hh + 3) / 4);
    Written(list, s.memory.Get());
#ifdef GOWJ_DEV_TOOLS
    list->ResolveQueryData(times.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, f.slot * kTimes, uint32_t(times.names[f.slot].size()), times.read.Get(), uint64_t(f.slot) * kTimes * 8);
#endif

    Transition(list, s.tally.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(s.tally_read.Get(), uint64_t(f.slot) * kTallyBytes, s.tally.Get(), 0, kTallyBytes);
    Transition(list, s.tally.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(s.tally.Get(), 0, s.zeros.Get(), 0, kTallyBytes);
    Transition(list, s.tally.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
  }
  Transition(list, s.positions.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
}

bool Invert3(const double m[9], double out[9]) {
  const double a = m[4] * m[8] - m[5] * m[7], b = m[5] * m[6] - m[3] * m[8], c = m[3] * m[7] - m[4] * m[6];
  const double det = m[0] * a + m[1] * b + m[2] * c;
  if (std::fabs(det) < 1e-30) return false;
  const double k = 1.0 / det;
  out[0] = a * k;
  out[1] = (m[2] * m[7] - m[1] * m[8]) * k;
  out[2] = (m[1] * m[5] - m[2] * m[4]) * k;
  out[3] = b * k;
  out[4] = (m[0] * m[8] - m[2] * m[6]) * k;
  out[5] = (m[2] * m[3] - m[0] * m[5]) * k;
  out[6] = c * k;
  out[7] = (m[1] * m[6] - m[0] * m[7]) * k;
  out[8] = (m[0] * m[4] - m[1] * m[3]) * k;
  return true;
}

float g_scale[3] = {1, 1, 1}, g_offset[3] = {};  // of this frame's scene draws

// How the camera of a frame sees: the shader turns a pixel and its depth into a position with this.
bool SetCamera(const SceneCamera& cam, bool jittered, uint32_t frame, uint32_t w, uint32_t h, Camera& c) {
  double clip[4][4];
  float jitter[2] = {};
  if (jittered) JitterPixelsForFrame(frame, jitter);
  const double shift[3] = {2.0 * jitter[0] / w, -2.0 * jitter[1] / h, 0.0};
  for (int r = 0; r < 4; ++r) {
    clip[r][3] = cam.c[r][3];
    for (int k = 0; k < 3; ++k) clip[r][k] = (cam.c[r][k] + shift[k] * cam.c[r][3]) * g_scale[k] + double(g_offset[k]) * cam.c[r][3];
  }
  // x, y and w of the clip position are three planes through the eye; solving them gives the position.
  const double m[9] = {clip[0][0], clip[1][0], clip[2][0], clip[0][1], clip[1][1], clip[2][1], clip[0][3], clip[1][3], clip[2][3]};
  double inv[9];
  if (!Invert3(m, inv)) return false;
  for (int i = 0; i < 3; ++i) {
    c.ray_x[i] = float(inv[i * 3]);
    c.ray_y[i] = float(inv[i * 3 + 1]);
    c.ray_0[i] = float(inv[i * 3 + 2]);
    c.eye[i] = float(-(inv[i * 3] * clip[3][0] + inv[i * 3 + 1] * clip[3][1] + inv[i * 3 + 2] * clip[3][3]));
  }
  double zw = 0, ww = 0;
  for (int r = 0; r < 3; ++r) {
    zw += clip[r][2] * clip[r][3];
    ww += clip[r][3] * clip[r][3];
  }
  const double a = zw / ww;
  for (int r = 0; r < 4; ++r) {
    c.clip[0][r] = float(clip[r][0]);
    c.clip[1][r] = float(clip[r][1]);
    c.clip[2][r] = float(clip[r][3]);
  }
  c.depth_a = float(a);
  c.depth_b = float(clip[3][2] - a * clip[3][3]);
  return true;
}

// almost: also one that moved a little, or whose shader is told the time.
bool SamePlace(const Mesh& m, const float* c, const float shift[3], uint64_t bitmap, bool almost = false) {
  for (uint32_t r = 0; r < kPlaceRows; ++r) {
    if (!(bitmap >> (kFirstPlaceRow + r) & 1)) continue;
    const float* mine = c + (kFirstPlaceRow + r) * 4;
    const float* theirs = m.place[r];
    if (std::memcmp(mine, theirs, 16) == 0) continue;
    // Some shaders are told here how far the picture is shifted for smooth edges.
    const auto tiny = [](const float* v) { return std::fabs(v[0]) < 0.002f && std::fabs(v[1]) < 0.002f && std::fabs(v[2]) < 0.002f; };
    if (tiny(mine) && tiny(theirs)) continue;
    double moved = 0;
    for (int i = 0; i < 4; ++i) moved += std::fabs(double(mine[i]) - theirs[i] - (i < 3 ? shift[i] : 0.0));
    const float size = std::max({std::fabs(mine[0]), std::fabs(mine[1]), std::fabs(mine[2]), std::fabs(shift[0]), std::fabs(shift[1]), std::fabs(shift[2])});
    if (almost ? !(moved < 2.0) : moved > 0.05 || size < 2.0f) return false;
  }
  return true;
}

void Forget(Mesh& m) {
  if (!m.kept) return;
  s.standing_positions.Give(m.positions, uint64_t(m.vertices) * (m.kind & kTextured ? kTexturedStride : kStride), 256);
  s.standing_trees.Give(m.tree, m.tree_size, 256);
  m.kept = false;
}

// What the rays along the picture found some frames ago. A mesh that the game no longer draws although it would be seen
// is gone.
void ReadTally(uint32_t slot) {
  auto& meshes = s.slot_meshes[slot];
  uint32_t* t = nullptr;
  const D3D12_RANGE range = {size_t(slot) * kTallyBytes, size_t(slot + 1) * kTallyBytes}, none = {};
  if (!meshes.empty() && SUCCEEDED(s.tally_read->Map(0, &range, reinterpret_cast<void**>(&t)))) {
    t += size_t(slot) * kTallyBytes / 4;
    for (size_t i = 0; i < meshes.size(); ++i) {
      const uint32_t in_front = t[16 + i * 2 + 1] & 0x7FFFFFFF, seen = t[16 + i * 2];
      const bool glows = t[16 + i * 2 + 1] >> 31;
      if (in_front < 3 && !glows && !(meshes[i].apart && seen >= 2)) continue;
      const auto found = s.meshes.equal_range(meshes[i].key);
      for (auto it = found.first; it != found.second; ++it) {
        Mesh& m = *it->second;
        if (m.serial != meshes[i].serial) continue;
        if (glows) m.glows = true;
        else if (meshes[i].apart && seen >= 2) ++m.clean;
        if (in_front >= 3 && s.number - m.last_seen > 2 * kSlots) {
          Forget(m);
          s.meshes.erase(it);
          ++s.gone;
        }
        break;
      }
    }
    // Doors that opened and walls that broke still stand in the files.
    for (size_t i = 0; i < s.slot_stands[slot].size(); ++i) {
      const uint32_t stand = s.slot_stands[slot][i];
      if ((t[16 + (s.slot_first_stand[slot] + i) * 2 + 1] & 0x7FFFFFFF) < 6 || stand >= s.stands.size() || s.stands[stand].gone) continue;
      s.stands[stand].gone = true;
      ++s.gone;
    }
#ifdef GOWJ_DEV_TOOLS
    if (s.number % 120 == 0 && t[0]) {
      const double all = (t[0] - t[1]) / 100.0;
      REXGPU_WARN("RAYS match: {:.1f}% within 0.1%, {:.1f}% within 0.5%, {:.1f}% within 2%, {:.1f}% nearer, {:.1f}% farther, {:.1f}% nothing hit; {} gone",
                  t[3] / all, t[4] / all, t[5] / all, t[6] / all, t[7] / all, t[2] / all, s.gone);
      REXGPU_WARN("RAYS lamps {}, brightness of the finished picture x {}", t[8], *reinterpret_cast<const float*>(t + 9));
      for (const Shadow& h : s.last_shadows)
        REXGPU_WARN("RAYS shadow: reach {:.0f}, light ({:.2f} {:.2f} {:.2f}) {}, dark {:.2f}, mask {:X}, {} casters",
                    1 / h.size, h.light[0], h.light[1], h.light[2], h.is_place ? "place" : "direction", h.dark, h.casters, s.last_casters);
    }
#endif
    s.tally_read->Unmap(0, &none);
  }
  meshes.clear();
  s.slot_stands[slot].clear();
}

// The game's own shader with a camera that leaves positions as they are.
std::unique_ptr<Recording> Prepare(D3D12CommandProcessor& cp, const float* c, const RayDraw& ray, ID3D12PipelineState* stream) {
  const MotionDraw& draw = ray.draw;
  uint32_t rows = 0;
  for (uint32_t w = 0; w < 4; ++w) rows += uint32_t(_mm_popcnt_u64(draw.float_bitmap[w]));
  auto r = std::make_unique<Recording>();
  uint8_t* upload = cp.GetConstantBufferPool().Request(cp.GetCurrentFrame(), rows * 16, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
                                                       nullptr, nullptr, &r->replaced);
  if (!upload) return nullptr;
  // c0..c3 come first. The shader ends with position.xyz * scale + offset * position.w, and w is 1 here.
  float matrix[4][4] = {};
  for (int i = 0; i < 3; ++i) {
    matrix[i][i] = 1.0f / ray.ndc_scale[i];
    matrix[3][i] = -ray.ndc_offset[i] / ray.ndc_scale[i];
  }
  matrix[3][3] = 1.0f;
  uint32_t at = 0;
  for (uint32_t w = 0; w < 4; ++w)
    for (uint64_t bits = draw.float_bitmap[w]; bits; bits &= bits - 1, ++at) {
      const uint32_t row = w * 64 + uint32_t(_tzcnt_u64(bits));
      std::memcpy(upload + at * 16, row < 4 ? matrix[row] : c + row * 4, 16);
    }
  r->stream = stream;
  r->restore = draw.pipeline;
  r->parameter = draw.constants_parameter;
  r->constants = draw.constants;
  r->count = draw.vertex_count;
  r->indexed = draw.indexed;
  return r;
}

DXGI_FORMAT Readable(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS: return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS: return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS: return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS: return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8G8_UNORM: return f;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

// The number of a texture in the shaders, 0 if it cannot be used.
uint32_t BindTexture(D3D12CommandProcessor& cp, ID3D12Resource* texture) {
  if (!texture) return 0;
  const auto known = s.bound_at.find(texture);
  if (known != s.bound_at.end()) {
    s.bound[known->second].last_used = cp.GetCurrentSubmission();
    return known->second;
  }
  const D3D12_RESOURCE_DESC desc = texture->GetDesc();
  const DXGI_FORMAT format = Readable(desc.Format);
  if (format == DXGI_FORMAT_UNKNOWN || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
      desc.DepthOrArraySize != 1)
    return 0;
  // Round and round: a place whose last use is long over is taken again.
  for (uint32_t tries = 0; tries < 64; ++tries) {
    const uint32_t at = s.next_bound;
    s.next_bound = s.next_bound + 1 < kTextures ? s.next_bound + 1 : 1;
    auto& b = s.bound[at];
    if (b.texture && b.last_used + 600 > cp.GetCompletedSubmission()) continue;
    if (b.texture) s.bound_at.erase(b.texture.Get());
    b.texture = texture;
    b.last_used = cp.GetCurrentSubmission();
    s.bound_at[texture] = at;
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = format;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = UINT(-1);
    D3D12_CPU_DESCRIPTOR_HANDLE handle = s.heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += size_t(kSlots * kTables * kTableSize + at) * s.step;
    s.device->CreateShaderResourceView(texture, &d, handle);
    return at;
  }
  return 0;
}

int View() {
#ifdef GOWJ_DEV_TOOLS
  return REXCVAR_GET(gowj_rays_view);
#else
  return 0;
#endif
}

// Takes in what was read from the files of the level, and builds a few of its trees.
void GrowLevel(D3D12CommandProcessor& cp, Frame& f, const float origin[3]) {
  if (!s.level_corners &&
      (!MakeBuffer(kLevelCorners, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, false, s.level_corners) ||
       !MakeBuffer(kLevelTrees, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true, s.level_trees) ||
       !MakeBuffer(uint64_t(kMaxPlaced) * 48, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, false, s.level_placed)))
    return;
  if (const auto chunk = PathTakeChunk()) {
    if (chunk->first) {
      s.things.clear();
      s.stands.clear();
      s.near_stands.clear();
      for (auto& list : s.slot_stands) list.clear();
      s.used_corners = s.used_level_trees = s.next_thing = 0;
    }
    uint64_t bytes = 0;
    for (const LevelScenery& t : chunk->scenery) bytes += (t.corners.size() * 4 + 255) & ~255ull;
    const uint32_t first = uint32_t(s.things.size()), first_stand = uint32_t(s.stands.size());
    ComPtr<ID3D12Resource> corners, rows;
    uint8_t *to = nullptr, *to_rows = nullptr;
    const size_t placed = std::min<size_t>(chunk->placed.size(), kMaxPlaced - first_stand);
    if (bytes && placed && s.used_corners + bytes <= kLevelCorners &&
        MakeBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false, corners) &&
        MakeBuffer(placed * 48, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false, rows) &&
        SUCCEEDED(corners->Map(0, nullptr, reinterpret_cast<void**>(&to))) && SUCCEEDED(rows->Map(0, nullptr, reinterpret_cast<void**>(&to_rows)))) {
      uint64_t at = 0;
      std::vector<std::array<float, 4>> spheres;
      for (const LevelScenery& t : chunk->scenery) {
        std::memcpy(to + at, t.corners.data(), t.corners.size() * 4);
        s.things.push_back({s.used_corners + at, 0, uint32_t(t.corners.size() / 3), t.two_sided, false});
        at += (t.corners.size() * 4 + 255) & ~255ull;
        float low[3] = {1e9f, 1e9f, 1e9f}, high[3] = {-1e9f, -1e9f, -1e9f};
        for (size_t i = 0; i < t.corners.size(); ++i) {
          low[i % 3] = std::min(low[i % 3], t.corners[i]);
          high[i % 3] = std::max(high[i % 3], t.corners[i]);
        }
        const float half[3] = {(high[0] - low[0]) / 2, (high[1] - low[1]) / 2, (high[2] - low[2]) / 2};
        spheres.push_back({low[0] + half[0], low[1] + half[1], low[2] + half[2], std::sqrt(half[0] * half[0] + half[1] * half[1] + half[2] * half[2])});
      }
      for (size_t i = 0; i < placed; ++i) {
        const LevelPlaced& p = chunk->placed[i];
        std::memcpy(to_rows + i * 48, p.rows, 48);
        s.stands.push_back({first + p.scenery, {}, {}, 0, chunk->scenery[p.scenery].corners.empty()});
        auto& stand = s.stands.back();
        std::memcpy(stand.rows, p.rows, 48);
        const auto& sphere = spheres[p.scenery];
        float largest = 0;
        for (int k = 0; k < 3; ++k) {
          stand.middle[k] = p.rows[k][0] * sphere[0] + p.rows[k][1] * sphere[1] + p.rows[k][2] * sphere[2] + p.rows[k][3];
          largest = std::max(largest, p.rows[0][k] * p.rows[0][k] + p.rows[1][k] * p.rows[1][k] + p.rows[2][k] * p.rows[2][k]);
        }
        stand.radius = sphere[3] * std::sqrt(largest);
      }
      corners->Unmap(0, nullptr);
      rows->Unmap(0, nullptr);
      f.copies.push_back({corners, s.level_corners.Get(), s.used_corners, bytes});
      f.copies.push_back({rows, s.level_placed.Get(), uint64_t(first_stand) * 48, placed * 48});
      s.used_corners += bytes;
      s.near_stale = true;
    }
    REXGPU_WARN("GOWJ path: {} things in {} places, {} MB", s.things.size(), s.stands.size(), s.used_corners >> 20);
  }
  uint32_t triangles = 0;
  for (; s.next_thing < s.things.size() && triangles < kLevelTriangles; ++s.next_thing) {
    auto& t = s.things[s.next_thing];
    if (t.vertices < 3) continue;
    D3D12_RAYTRACING_GEOMETRY_DESC g;
    const auto in = TreeOf(t.corners, t.vertices, 12, false, g, true);
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
    s.device->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
    const uint64_t scratch = (info.ScratchDataSizeInBytes + 255) & ~255ull, size = (info.ResultDataMaxSizeInBytes + 255) & ~255ull;
    if (scratch > kScratch || s.used_level_trees + size > kLevelTrees) continue;
    if (s.used_scratch + scratch > kScratch) s.used_scratch = 0;
    Build b = {};
    b.positions = t.corners;
    b.vertices = t.vertices;
    b.stride = 12;
    b.level = true;
    t.tree = s.used_level_trees;
    b.tree = s.level_trees->GetGPUVirtualAddress() + t.tree;
    b.scratch = s.used_scratch;
    s.used_scratch += scratch;
    s.used_level_trees += size;
    t.built = true;
    triangles += t.vertices / 3;
    f.builds.push_back(b);
    s.near_stale = true;
  }
  // What is near enough to matter, seen from here.
  float moved = 0;
  for (int i = 0; i < 3; ++i) moved += std::fabs(origin[i] - s.near_origin[i]);
  if ((!s.near_stale || s.number % 30) && moved < 400.0f) return;
  s.near_stale = false;
  std::memcpy(s.near_origin, origin, sizeof s.near_origin);
  std::vector<std::pair<float, uint32_t>> order;
  for (uint32_t i = 0; i < s.stands.size(); ++i) {
    const auto& stand = s.stands[i];
    if (stand.gone || !s.things[stand.thing].built) continue;
    float d2 = 0;
    for (int k = 0; k < 3; ++k) d2 += (stand.middle[k] + origin[k]) * (stand.middle[k] + origin[k]);
    const float d = std::max(std::sqrt(d2) - stand.radius, 1.0f);
    if (stand.radius > d * 0.01f) order.emplace_back(d / stand.radius, i);
  }
  constexpr size_t kMost = 10000;
  if (order.size() > kMost) {
    std::nth_element(order.begin(), order.begin() + kMost, order.end());
    order.resize(kMost);
  }
  s.near_stands.clear();
  for (const auto& [importance, i] : order) s.near_stands.push_back(i);
}

}  // namespace

bool RaysEnabled(D3D12CommandProcessor& cp) { return REXCVAR_GET(gowj_ray_tracing) && Init(cp); }

bool RaysDone() { return s.done; }

bool RaysMayGlow() {
  Mesh* m = std::exchange(s.noted, nullptr);
  // Most surfaces give off nothing. One that was seen without often enough is only looked at again now and then.
  if (m && m->kept && !m->glows && m->clean >= 24 && (s.number + m->serial) % 128) return false;
  if (m) m->glow_drawn = s.number;
  return true;
}

GlowTarget RaysGlowTarget(D3D12CommandProcessor& cp, const RayTarget& like, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) {
  if (s.done || !PathFrame()) return GlowTarget::kNone;
  D3D12_RESOURCE_DESC d = like.color->GetDesc();
  if (s.apart_open) {
    rtv = s.apart_view->GetCPUDescriptorHandleForHeapStart();
    return s.apart_format == like.format ? GlowTarget::kReady : GlowTarget::kNone;
  }
  if (!s.apart || s.apart->GetDesc().Width != d.Width || s.apart->GetDesc().Height != d.Height || s.apart_format != like.format) {
    if (!s.frame) return GlowTarget::kNone;
    if (s.apart) s.frame->retired.push_back(s.apart);
    s.apart = nullptr;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_CLEAR_VALUE black = {like.format, {}};
    if (FAILED(s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kReadable, &black, IID_PPV_ARGS(&s.apart)))) return GlowTarget::kNone;
    if (!s.apart_view) {
      D3D12_DESCRIPTOR_HEAP_DESC h = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (FAILED(s.device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&s.apart_view)))) return GlowTarget::kNone;
    }
    s.apart_format = like.format;
    D3D12_RENDER_TARGET_VIEW_DESC v = {like.format, D3D12_RTV_DIMENSION_TEXTURE2D};
    s.device->CreateRenderTargetView(s.apart.Get(), &v, s.apart_view->GetCPUDescriptorHandleForHeapStart());
  }
  s.apart_open = true;
  cp.GetDeferredCommandList().Callback(
      [](ID3D12GraphicsCommandList* list, void*) {
        Transition(list, s.apart.Get(), kReadable, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float black[4] = {};
        list->ClearRenderTargetView(s.apart_view->GetCPUDescriptorHandleForHeapStart(), black, 0, nullptr);
      },
      nullptr);
  return GlowTarget::kOpened;
}

bool RaysMissedLastFrame() { return s.number - s.last_usual > 2; }

#ifdef GOWJ_DEV_TOOLS
struct Stopwatch {
  double& sum;
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  ~Stopwatch() { sum += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
};
#define STOPWATCH(sum) Stopwatch watch{sum}
#else
#define STOPWATCH(sum) (void)0
#endif

// A character or what it holds: where its indices are, and how it stands in the world (c7..c10, in every shader with bones).
static uint64_t Who(const RegisterFile& regs, uint32_t indices) {
  return XXH3_64bits_withSeed(&regs.values[XE_GPU_REG_SHADER_CONSTANT_000_X + 7 * 4], 4 * 16, indices);
}

// Where it stands: c10 is seen from the eye, which is in c5.
static Coloured Standing(const RegisterFile& regs, uint32_t indices) {
  const float* c = reinterpret_cast<const float*>(&regs.values[XE_GPU_REG_SHADER_CONSTANT_000_X]);
  return {indices, {c[40] + c[20], c[41] + c[21], c[42] + c[22]}};
}

bool RaysColourComes(const RegisterFile& regs, uint32_t indices) {
  const Coloured one = Standing(regs, indices);
  for (const Coloured& o : s.coloured_last) {
    const float x = o.place[0] - one.place[0], y = o.place[1] - one.place[1], z = o.place[2] - one.place[2];
    if (o.indices == indices && x * x + y * y + z * z < 24.0f * 24.0f) return true;
  }
  return false;
}

bool RaysHasColour(const RegisterFile& regs, uint32_t indices) {
  if (s.done) return false;
  if (s.coloured.size() < 512) s.coloured.push_back(Standing(regs, indices));
  const uint64_t who = Who(regs, indices);
  for (auto& [mesh, buffer] : s.now) {
    if (mesh.who != who) continue;
    mesh.who = 0;
    if (!(mesh.kind & kBlank)) return true;
    mesh.kind &= ~kBlank;
    return false;
  }
  return false;
}

bool RaysNoteDraw(D3D12CommandProcessor& cp, const RegisterFile& regs, const RayDraw& ray) {
  STOPWATCH(s.note_ms);
  s.noted = nullptr;
  if ((s.done && !ray.glass) || !RaysEnabled(cp) || (ray.glass && REXCVAR_GET(gowj_ray_glass) <= 0)) return false;
  const MotionDraw& draw = ray.draw;
  if (ray.ndc_scale[0] == 0 || ray.ndc_scale[1] == 0 || ray.ndc_scale[2] == 0) return false;
  if (!s.frame) {
    s.frame = std::make_unique<Frame>();
    if (!ray.glass) {
      std::memcpy(g_scale, ray.ndc_scale, sizeof g_scale);
      std::memcpy(g_offset, ray.ndc_offset, sizeof g_offset);
    }
  }
  const float* c = reinterpret_cast<const float*>(&regs.values[XE_GPU_REG_SHADER_CONSTANT_000_X]);
  const float* origin = c + 5 * 4;
  const uint64_t key = draw.vs_hash ^ (draw.geometry * 0x9E3779B97F4A7C15ull) ^ (uint64_t(draw.vertex_count) << 40);

  const uint32_t sides = ray.two_sided ? D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE
                         : ray.front_clockwise ? D3D12_RAYTRACING_INSTANCE_FLAG_NONE
                                               : D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_FRONT_COUNTERCLOCKWISE;
  // Where no lamp of the game reaches a character, its shader is one without any light.
  const uint32_t unlit = ray.blank || (ray.unlit && ray.skinned) ? kBlank : ray.unlit ? kUnlit : ray.held_lamp ? kHeldLamp : 0;
  const uint32_t kind = (ray.shiny ? kShines : 0) | (ray.skinned ? kPerson : 0) | (ray.coordinate >= 0 ? kTextured : 0) | (ray.holes ? kHoles : 0) | unlit | (ray.two_sided ? kTwoSided : 0) | (ray.glass ? kIsGlass : 0);
  Mesh* mesh = nullptr;
  if (!ray.skinned) {
    const auto range = s.meshes.equal_range(key);
    const bool never_seen = range.first == range.second;
    for (auto it = range.first; it != range.second && !mesh; ++it) {
      const Mesh& m = *it->second;
      const float shift[3] = {origin[0] - m.origin[0], origin[1] - m.origin[1], origin[2] - m.origin[2]};
      if (SamePlace(m, c, shift, draw.float_bitmap[0])) mesh = it->second.get();
    }
    for (auto it = range.first; it != range.second && !mesh; ++it) {
      Mesh& m = *it->second;
      const float shift[3] = {origin[0] - m.origin[0], origin[1] - m.origin[1], origin[2] - m.origin[2]};
      if (m.last_seen == s.number || m.last_seen + 2 < s.number || !SamePlace(m, c, shift, draw.float_bitmap[0], true)) continue;
      Forget(m);
      std::memcpy(m.place, c + kFirstPlaceRow * 4, sizeof m.place);
      std::memcpy(m.origin, origin, sizeof m.origin);
      m.first_seen = s.number;
      mesh = &m;
    }
    if (!mesh) {
      auto made = std::make_unique<Mesh>();
      mesh = made.get();
      mesh->key = key;
      mesh->serial = ++s.serial;
      std::memcpy(mesh->place, c + kFirstPlaceRow * 4, sizeof mesh->place);
      std::memcpy(mesh->origin, origin, sizeof mesh->origin);
      mesh->vertices = draw.vertex_count / 3 * 3;
      mesh->first_seen = never_seen ? s.number - kStandstill : s.number;
      mesh->sides = sides;
      mesh->kind = kind;
      mesh->channel = ray.channel;
      s.meshes.emplace(key, std::move(made));
    } else if (mesh->last_seen == s.number && !ray.glass) {
      return false;  // drawn again, with another material
    }
    if (PathFrame()) mesh->kind = (mesh->kind & ~(kUnlit | kBlank | kHeldLamp)) | unlit;
    if (mesh->last_seen != s.number) mesh->seen_before = mesh->last_seen;
    s.noted = mesh;
    mesh->last_seen = s.number;
    for (int i = 0; i < 2; ++i)  // the game may have loaded a sharper one
      if (mesh->textures[i].Get() != ray.textures[i]) mesh->textures[i] = ray.textures[i];
    if (ray.glass) mesh->order = s.panes_drawn++;
    if (mesh->kept) {
      if (ray.glass && mesh->pane_frame == s.number) {
        s.drawn[mesh->pane >> 5] |= 1u << (mesh->pane & 31);
        s.pane_waits = true;
      }
      return false;
    }
  }

  const uint32_t stride = ray.coordinate >= 0 ? kTexturedStride : kStride;
  const auto [stream, soon] = streams.Get(draw, ray.coordinate >= 0 ? 2 + uint32_t(ray.coordinate) : 0);
  if (!stream) {
    s.waiting += soon;
    return false;
  }
  const uint32_t vertices = draw.vertex_count / 3 * 3;
  if (!vertices || s.frame->recordings.size() >= kMaxDraws) return false;
  const bool keep = mesh && s.number - mesh->first_seen >= kStandstill;
  if (ray.glass && !keep) return false;  // it is traced in the next frame, where it only stands right if it stands still
  if (keep) {
    if (s.kept_now >= kKeptPerFrame || (s.kept_now && s.kept_vertices + vertices > kKeptVertices)) return false;
    ++s.kept_now;
    s.kept_vertices += vertices;
  }
  D3D12_RAYTRACING_GEOMETRY_DESC g;
  const auto in = TreeOf(0, vertices, stride, !keep, g);
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
  s.device->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
  const uint64_t scratch = (info.ScratchDataSizeInBytes + 255) & ~255ull, size = (info.ResultDataMaxSizeInBytes + 255) & ~255ull;
  const uint64_t bytes = uint64_t(vertices) * stride;
  if (scratch > kScratch) return false;
  auto r = Prepare(cp, c, ray, stream);
  if (!r) return false;

  Build b = {};
  b.vertices = vertices;
  b.stride = stride;
  b.moving = !keep;
  if (keep) {
    const uint64_t at = s.standing_positions.Take(bytes, 256);
    const uint64_t tree = at == UINT64_MAX ? at : s.standing_trees.Take(size, 256);
    if (tree == UINT64_MAX) {
      if (at != UINT64_MAX) s.standing_positions.Give(at, bytes, 256);
      ++s.dropped;
      return false;
    }
    mesh->positions = at;
    mesh->tree = tree;
    mesh->tree_size = size;
    mesh->kept = true;
    std::memcpy(mesh->place, c + kFirstPlaceRow * 4, sizeof mesh->place);
    std::memcpy(mesh->origin, origin, sizeof mesh->origin);
    b.positions = at;
    b.tree = s.standing->GetGPUVirtualAddress() + tree;
  } else {
    if (s.used_positions + bytes > kMovingPositions || s.used_trees + size > kMovingTrees) {
      ++s.dropped;
      return false;
    }
    b.positions = kStandingPositions + s.used_positions;
    b.tree = s.moving->GetGPUVirtualAddress() + s.used_trees;
    s.used_positions += (bytes + 255) & ~255ull;
    s.used_trees += size;
    Mesh m;
    m.positions = b.positions;
    m.tree = b.tree;
    m.sides = sides;
    m.kind = kind | kMoves;
    if (ray.skinned) m.who = Who(regs, ray.indices);
    m.channel = ray.channel;
    for (int i = 0; i < 2; ++i) m.textures[i] = ray.textures[i];
    s.now.emplace_back(m, ray.vertex_buffer);
  }
  if (s.used_scratch + scratch > kScratch) s.used_scratch = 0;
  b.scratch = s.used_scratch;
  s.used_scratch += scratch;

  r->view = {s.positions->GetGPUVirtualAddress() + b.positions, bytes, s.counters->GetGPUVirtualAddress() + s.frame->recordings.size() * 8};
  DeferredCommandList& list = cp.GetDeferredCommandList();
  if (!s.open) {
    list.Callback(&BeginStream, nullptr);
    s.open = true;
  }
  list.Callback(&Record, r.get());
  s.frame->recordings.push_back(std::move(r));
  s.frame->builds.push_back(b);
  return true;
}

// Ends the capture of this frame. The trees are built even when nothing is traced: the meshes count as kept.
static void Finish(D3D12CommandProcessor& cp) {
  DeferredCommandList& list = cp.GetDeferredCommandList();
  if (!s.open) list.Callback(&BeginStream, nullptr);
  s.open = false;
  s.frame->submission = cp.GetCurrentSubmission();
  cp.SubmitBarriers();
  list.Callback(&Run, s.frame.get());
  s.frames.push_back(std::move(s.frame));
  s.moving_last = s.now.size();
  s.coloured_last.swap(s.coloured);
  s.coloured.clear();
  s.now.clear();
  s.used_positions = s.used_trees = s.used_scratch = 0;
  s.last_shadows = s.shadows;
  s.last_casters = uint32_t(s.casters.size());
  s.shadows.clear();
  s.casters.clear();
}

void RaysNoteCaster(uint32_t vertex_buffer) {
  if (!s.done && s.casters.size() < 256) s.casters.emplace_back(vertex_buffer, uint32_t(s.shadows.size()));
}

bool RaysTakeShadow(D3D12CommandProcessor& cp, const RegisterFile& regs) {
  // Only where the last frame had its rays: a shadow that is taken and not traced would be missing.
  if (PathFrame() && !s.done) return true;
  if (s.done || !s.frame || s.past_number + 1 != s.number || !RaysEnabled(cp) || REXCVAR_GET(gowj_ray_shadows) <= 0) return false;
  const float* p = reinterpret_cast<const float*>(&regs.values[XE_GPU_REG_SHADER_CONSTANT_256_X]);
  // c13..c16 lead from the picture (x * w, y * w, w, 1) to the shadow map. With the camera's matrix in front they lead
  // there from a position.
  const float* to_map = p + 13 * 4;
  const auto& cam = State().camera.c;
  float m[16];
  for (int r = 0; r < 4; ++r)
    for (int k = 0; k < 4; ++k)
      m[r * 4 + k] = cam[r][0] * to_map[k] + cam[r][1] * to_map[4 + k] + cam[r][3] * to_map[8 + k] + (r == 3 ? to_map[12 + k] : 0.0f);
  Shadow shadow = {};
  std::memcpy(shadow.middle, p + 3 * 4, 12);
  shadow.size = p[3 * 4 + 3];
  shadow.dark = (p[7 * 4] + p[7 * 4 + 1] + p[7 * 4 + 2]) / 3.0f;
  // There are five bits for casters: what comes later shares one.
  shadow.casters = 4u << (s.shadows.size() % 5);
  if (s.shadows.size() >= kMaxShadows) return true;
  if (!(shadow.size > 1e-5f) || !(shadow.size < 1.0f) || !(shadow.dark >= 0) || !(shadow.dark < 1.0f)) return false;
  const double w[3] = {m[3], m[7], m[11]};
  if (w[0] * w[0] + w[1] * w[1] + w[2] * w[2] > 1e-9) {
    // A cone of light: it starts where x, y and w are all zero.
    const double planes[9] = {m[0], m[4], m[8], m[1], m[5], m[9], w[0], w[1], w[2]};
    double inv[9];
    if (!Invert3(planes, inv)) return false;
    for (int i = 0; i < 3; ++i) shadow.light[i] = float(-(inv[i * 3] * m[12] + inv[i * 3 + 1] * m[13] + inv[i * 3 + 2] * m[15]));
    shadow.is_place = 1.0f;
  } else {
    const float z[3] = {m[2], m[6], m[10]};
    const float length = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
    if (!(length > 0)) return false;
    for (int i = 0; i < 3; ++i) shadow.light[i] = -z[i] / length;
  }
  s.shadows.push_back(shadow);
  return true;
}

void RaysNoteFinished(ID3D12Resource* picture) {
  if (!s.ok || !s.done) return;
  const DXGI_FORMAT format = picture->GetDesc().Format;
  if (format != DXGI_FORMAT_R10G10B10A2_TYPELESS && format != DXGI_FORMAT_R10G10B10A2_UNORM) return;
  s.finished = picture;
}

bool RaysNoteSparks(D3D12CommandProcessor& cp, const RegisterFile& regs, const RayDraw& ray) {
  if (!s.done || !RaysEnabled(cp) || REXCVAR_GET(gowj_ray_glow) <= 0) return false;
  const uint32_t corners = ray.sprites ? 4 : 3, vertices = ray.draw.vertex_count / corners * corners;
  uint32_t& used = ray.sprites ? s.spark_vertices : s.glow_vertices;
  if (!vertices || s.spark_draws >= kSparkDraws || used + vertices > (ray.sprites ? kSparkVertices : kGlowVertices) || !ray.ndc_scale[2])
    return false;
  ID3D12PipelineState* stream = streams.Get(ray.draw, ray.sprites).first;
  if (!stream) return false;
  auto r = Prepare(cp, reinterpret_cast<const float*>(&regs.values[XE_GPU_REG_SHADER_CONSTANT_000_X]), ray, stream);
  if (!r) return false;
  r->points = ray.sprites;
  r->count = vertices;
  r->view = {s.sparks->GetGPUVirtualAddress() + uint64_t(used + (ray.sprites ? 0 : kSparkVertices)) * kStride, uint64_t(vertices) * kStride,
             s.spark_counters->GetGPUVirtualAddress() + s.spark_draws * 8};
  DeferredCommandList& list = cp.GetDeferredCommandList();
  if (!s.sparks_open) {
    s.sparks_open = true;
    list.Callback(
        [](ID3D12GraphicsCommandList* l, void*) {
          Transition(l, s.spark_counters.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
          l->CopyBufferRegion(s.spark_counters.Get(), 0, s.zeros.Get(), 0, kSparkDraws * 8);
          Transition(l, s.spark_counters.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT);
          Transition(l, s.sparks.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_STREAM_OUT);
        },
        nullptr);
  }
  list.Callback(&Record, r.get());
  used += vertices;
  ++s.spark_draws;
  s.spark_recordings.push_back(std::move(r));
  return true;
}

bool RaysPaneWaits(bool last_chance) {
  if (last_chance && s.done)
    for (int i = 0; i < 8; ++i)
      if (const uint32_t missing = s.expected[i] & ~s.laid[i]) {
        s.drawn[i] |= missing;
        s.pane_waits = true;
      }
  return s.pane_waits;
}

bool RaysLayPanes(D3D12CommandProcessor& cp, const RayTarget& target) {
  if (!s.pane_waits) return false;
  s.pane_waits = false;
  if (s.frames.empty() || !s.done || !s.passes["panes"]) return false;
  auto o = std::make_unique<decltype(s)::Overlay>();
  o->frame = s.frames.back().get();
  if (!o->frame->trace) return false;
  o->target = target;
  uint8_t* upload = cp.GetConstantBufferPool().Request(cp.GetCurrentFrame(), sizeof s.drawn, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr, &o->constants);
  if (!upload || o->target.format != o->frame->target.format) return false;
  std::memcpy(upload, s.drawn, sizeof s.drawn);
  for (int i = 0; i < 8; ++i) s.laid[i] |= s.drawn[i];
  std::memset(s.drawn, 0, sizeof s.drawn);
  o->frame->submission = cp.GetCurrentSubmission();
  cp.GetDeferredCommandList().Callback(
      [](ID3D12GraphicsCommandList* list, void* user) {
        const auto& o = *static_cast<const decltype(s)::Overlay*>(user);
        Frame& f = *o.frame;
        if (f.tables >= kTables) return;
        ID3D12DescriptorHeap* heaps[] = {s.heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(s.root.Get());
        list->SetPipelineState(s.passes["panes"].Get());
        list->SetGraphicsRootConstantBufferView(0, s.upload->GetGPUVirtualAddress() + ConstantsAt(f.slot));
        list->SetGraphicsRootConstantBufferView(11, o.constants);
        Views v;
        v.panes = s.panes.Get();
        v.bent = s.bent.Get();
        list->SetGraphicsRootDescriptorTable(7, Bind(f, v, {}));
        list->OMSetRenderTargets(1, &o.target.rtv, FALSE, nullptr);
        const D3D12_VIEWPORT vp = {0, 0, float(f.constants.size[0]), float(f.constants.size[1]), 0, 1};
        const D3D12_RECT rect = {0, 0, LONG(f.constants.size[0]), LONG(f.constants.size[1])};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &rect);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
      },
      o.get());
  s.overlays[s.overlay_ring].push_back(std::move(o));
  ++s.overlays_laid;
  return true;
}

bool RaysTrace(D3D12CommandProcessor& cp, const RayTarget& target, ID3D12Resource* depth, bool usual_place) {
  if (s.done || !s.frame || !depth || !target.color) return false;
  const FrameState& st = State();
  if (!st.camera.valid) return false;
  STOPWATCH(s.trace_ms);
  Frame& f = *s.frame;
  const uint32_t slot = s.number % kSlots;
  if (s.slot_submission[slot] > cp.GetCompletedSubmission()) return false;
  const uint32_t w = st.scene_w * st.scale_x, h = st.scene_h * st.scale_y;
  Constants& c = f.constants;
  c.size[0] = w;
  c.size[1] = h;
  c.cell = REXCVAR_GET(gowj_ray_quality) == "low" ? 3 : 2;
  c.samples = REXCVAR_GET(gowj_ray_quality) == "ultra" ? 4 : 1;
  c.path = PathFrame();
  if (c.path)
    if (const auto level = PathTakeLevel()) {
      ComPtr<ID3D12Resource> buffer;
      void* mapped = nullptr;
      if (MakeBuffer(level->words.size() * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false, buffer) && SUCCEEDED(buffer->Map(0, nullptr, &mapped))) {
        std::memcpy(mapped, level->words.data(), level->words.size() * 4);
        buffer->Unmap(0, nullptr);
        if (s.level) f.retired.push_back(s.level);
        s.level = buffer;
      }
    }
  f.level = s.level;
  c.world = s.world * 2 + c.path;  // the two ways to trace remember different things
  c.ray_size[0] = (w + c.cell - 1) / c.cell;
  c.ray_size[1] = (h + c.cell - 1) / c.cell;
  c.frame = s.number;
  c.view = View();
  if (!SetCamera(st.camera, st.jitter_this_frame, st.frame, w, h, c.now)) return false;
  if (s.width != w || s.height != h || s.cell != c.cell) {
    for (int i = 0; i < 2; ++i) f.retired.insert(f.retired.end(), {s.guide[i], s.light[i], s.about[i], s.soft[i], s.soft_about[i], s.mirror[i], s.gloss[i], s.direct[i], s.direct_about[i], s.way[i], s.way_about[i], s.soft_way[i], s.soft_way_about[i]});
    f.retired.insert(f.retired.end(), {s.raw, s.raw_about, s.shown, s.lit, s.soft_mirror, s.soft_gloss, s.soft_direct, s.soft_direct_about, s.material, s.after, s.sent, s.panes, s.bent, s.copy, s.raw_way, s.bumpy, s.painted});
    const uint32_t hw = c.ray_size[0], hh = c.ray_size[1];
    for (int i = 0; i < 2; ++i) {
      s.guide[i] = MakePicture(hw, hh, kLightFormat);
      s.light[i] = MakePicture(hw, hh, kLightFormat);
      s.about[i] = MakePicture(hw, hh, kAboutFormat);
      s.soft[i] = MakePicture(hw, hh, kLightFormat);
      s.soft_about[i] = MakePicture(hw, hh, kAboutFormat);
      s.mirror[i] = MakePicture(hw, hh, kLightFormat);
      s.gloss[i] = MakePicture(hw, hh, kAboutFormat);
      s.direct[i] = MakePicture(hw, hh, kLightFormat);
      s.direct_about[i] = MakePicture(hw, hh, kAboutFormat);
      s.way[i] = MakePicture(hw, hh, kLightFormat);
      s.way_about[i] = MakePicture(hw, hh, kAboutFormat);
      s.soft_way[i] = MakePicture(hw, hh, kLightFormat);
      s.soft_way_about[i] = MakePicture(hw, hh, kAboutFormat);
    }
    s.raw = MakePicture(hw, hh, kLightFormat);
    s.raw_way = MakePicture(hw, hh, kLightFormat);
    s.bumpy = MakePicture(w, h, DXGI_FORMAT_R10G10B10A2_UNORM);
    s.painted = MakePicture(w, h, kLitFormat);
    s.raw_about = MakePicture(hw, hh, kAboutFormat);
    s.shown = MakePicture((w + 1) / 2, (h + 1) / 2, kLightFormat);
    s.soft_mirror = MakePicture(hw, hh, kLightFormat);
    s.soft_gloss = MakePicture(hw, hh, kAboutFormat);
    s.soft_direct = MakePicture(hw, hh, kLightFormat);
    s.soft_direct_about = MakePicture(hw, hh, kAboutFormat);
    s.material = MakePicture(hw, hh, kLightFormat);
    s.after = MakePicture((w + 3) / 4, (h + 3) / 4, kLitFormat);
    s.sent = MakePicture((w + 3) / 4, (h + 3) / 4, kLitFormat);
    s.panes = MakePicture(hw, hh, kLightFormat);
    s.bent = MakePicture(hw, hh, kLightFormat);
    s.copy = MakePicture(w, h, kLightFormat);
    s.lit = MakePicture((w + 3) / 4, (h + 3) / 4, kLitFormat);
    s.denoiser = nullptr;
    s.width = w;
    s.height = h;
    s.cell = c.cell;
    s.past_number = 0;
  }
  if (c.path && REXCVAR_GET(gowj_ray_denoiser) == "nrd" && !s.denoiser_failed) {
    if (!s.denoiser) {
      f.retired.insert(f.retired.end(), {s.told_normal, s.told_depth, s.moved});
      s.moved = MakeMoved(w, h);
      s.told_normal = MakePicture(c.ray_size[0], c.ray_size[1], DXGI_FORMAT_R10G10B10A2_UNORM);
      s.told_depth = MakePicture(c.ray_size[0], c.ray_size[1], DXGI_FORMAT_R32_FLOAT);
      s.denoiser = MakeDenoiser(s.device.Get(), c.ray_size[0], c.ray_size[1], kSlots);
      s.denoiser_failed = !s.denoiser;
    }
    f.denoiser = s.denoiser;
  }
  c.smoothed = f.denoiser != nullptr;
  if (f.denoiser) {
    float shift[2] = {}, last[2] = {};
    if (st.jitter_this_frame) JitterPixelsForFrame(st.frame, shift);
    if (st.ended_jittered) JitterPixelsForFrame(st.frame - 1, last);
    c.shaken[0] = (last[0] - shift[0]) / float(w);
    c.shaken[1] = (last[1] - shift[1]) / float(h);
    f.moving = MotionPrepareEarly(cp, s.moved.Get(), depth, w, h, shift[0], shift[1]);
    c.moves = f.moving != nullptr;
  }
  const SceneCamera& prev = st.prev_camera;
  static const auto begin = std::chrono::steady_clock::now();
  c.seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - begin).count();
  // What was seen of the sky counts for the surroundings of the place it was seen from.
  float moved = 0;
  for (int i = 0; i < 3; ++i) moved += std::fabs(st.camera.c[5][i] - s.sky_origin[i]);
  f.elsewhere = s.sky_world != s.world || moved > 2500.0f;
  if (f.elsewhere) {
    s.sky_world = s.world;
    std::memcpy(s.sky_origin, st.camera.c[5], sizeof s.sky_origin);
  }
  c.has_past = s.past_number + 1 == s.number && prev.valid && SetCamera(prev, st.ended_jittered, st.frame - 1, w, h, c.before);
  for (int i = 0; i < 3; ++i) {
    c.origin[i] = st.camera.c[5][i];
    c.travel[i] = prev.c[5][i] - st.camera.c[5][i];
    if (std::fabs(c.travel[i]) > 3000.0f) c.has_past = 0;
  }
  // The two ways to trace keep different things of the last frame.
  if (c.path != std::exchange(s.last_path, c.path)) c.has_past = 0;
  if (c.path && !s.things.empty() && s.next_thing >= s.things.size()) c.path = 2;  // all of the level is there
  c.reach = float(REXCVAR_GET(gowj_ray_reach));
  c.occlusion_strength = float(REXCVAR_GET(gowj_ray_occlusion));
  const float strength = float(REXCVAR_GET(gowj_ray_strength));
  c.bounce_strength = 2.6f * strength * float(REXCVAR_GET(gowj_ray_bounce));
  c.mirror_strength = 4.5f * strength * float(REXCVAR_GET(gowj_ray_reflections));
  c.shadow_strength = float(REXCVAR_GET(gowj_ray_shadows));
  c.glow_strength = 1.6f * strength * float(REXCVAR_GET(gowj_ray_glow));
  if (c.path) {
    // The light is worked out as it is: nothing has to stand out against what the game painted.
    c.bounce_strength = float(REXCVAR_GET(gowj_ray_bounce));
    c.glow_strength = 0.7f * float(REXCVAR_GET(gowj_ray_glow));
  }
  c.shadow_count = uint32_t(s.shadows.size());
  std::copy(s.shadows.begin(), s.shadows.end(), c.shadows);
  c.spark_count = c.has_past && s.finished ? s.spark_vertices : 0;
  c.glow_count = c.has_past && s.finished ? s.glow_vertices : 0;
  f.finished = std::move(s.finished);
  f.sparks_open = s.sparks_open;
  f.apart_open = s.apart_open;
  s.apart_open = false;
  s.sparks_open = false;
  s.spark_vertices = s.glow_vertices = s.spark_draws = 0;
  for (auto& r : s.spark_recordings) f.recordings.push_back(std::move(r));
  s.spark_recordings.clear();
  s.past = 1 - s.past;
  f.current = 1 - s.past;
  s.past_number = s.number;

  ReadTally(slot);
#ifdef GOWJ_DEV_TOOLS
  uint64_t frequency = 0;
  cp.GetD3D12Provider().GetDirectQueue()->GetTimestampFrequency(&frequency);
  ReadClock(slot, frequency);
#endif
  auto* descs = reinterpret_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(s.mapped + DescsAt(slot));
  auto* instances = reinterpret_cast<Instance*>(s.mapped + InstancesAt(slot));
  uint32_t n = 0;
  auto add = [&](const Mesh& m, D3D12_GPU_VIRTUAL_ADDRESS tree, const float shift[3]) {
    if (n >= kMaxInstances) return;
    D3D12_RAYTRACING_INSTANCE_DESC d = {};
    for (int i = 0; i < 3; ++i) {
      d.Transform[i][i] = 1.0f;
      d.Transform[i][3] = shift[i];
    }
    d.InstanceID = n;
    d.InstanceMask = m.kind & kIsGlass ? 0x80 : m.kind & kMoves ? 2 : 1;
    d.Flags = m.sides | (m.kind & (kHoles | kIsGlass) ? D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE : D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE);
    d.AccelerationStructure = tree;
    descs[n] = d;
    uint32_t textures = 0;
    if (m.kind & kTextured) textures = BindTexture(cp, m.textures[0].Get()) | BindTexture(cp, m.textures[1].Get()) << 16;
    instances[n++] = {uint32_t(m.positions / 4), m.kind, textures, m.channel};
  };
  const float* origin = st.camera.c[5];
  std::vector<Mesh*> glass;
  for (const auto& [key, m] : s.meshes) {
    if (!m->kept) continue;
    if (m->kind & kIsGlass) {
      // There as long as the game draws it. What is hidden behind something it only draws every second frame.
      if (m->last_seen + std::clamp(m->last_seen - m->seen_before, 1u, 2u) == s.number) glass.push_back(m.get());
      continue;
    }
    const float shift[3] = {origin[0] - m->origin[0], origin[1] - m->origin[1], origin[2] - m->origin[2]};
    add(*m, s.standing->GetGPUVirtualAddress() + m->tree, shift);
    s.slot_meshes[slot].push_back({key, m->serial, m->glow_drawn == s.number});
  }
  std::sort(glass.begin(), glass.end(), [](const Mesh* a, const Mesh* b) { return a->order < b->order; });
  for (Mesh* m : glass) {
    if (c.glass_count >= 256) break;
    s.expected[c.glass_count >> 5] |= 1u << (c.glass_count & 31);
    m->channel = m->pane = c.glass_count++;
    m->pane_frame = s.number;
    const float shift[3] = {origin[0] - m->origin[0], origin[1] - m->origin[1], origin[2] - m->origin[2]};
    add(*m, s.standing->GetGPUVirtualAddress() + m->tree, shift);
    s.slot_meshes[slot].push_back({m->key, m->serial, false});
  }
  const uint32_t standing = n;
  const float none[3] = {};
  for (const auto& [m, vertex_buffer] : s.now) {
    const uint32_t at = n;
    add(m, m.tree, none);
    for (const auto& [buffer, shadow] : s.casters)
      if (buffer == vertex_buffer && at < n) descs[at].InstanceMask |= 4u << (shadow % 5);
  }
  if (c.path) {
    GrowLevel(cp, f, origin);
    s.slot_first_stand[slot] = n;
    for (const uint32_t i : s.near_stands) {
      const auto& stand = s.stands[i];
      const auto& thing = s.things[stand.thing];
      if (stand.gone || n >= kMaxInstances) continue;
      D3D12_RAYTRACING_INSTANCE_DESC d = {};
      std::memcpy(d.Transform, stand.rows, sizeof d.Transform);
      for (int k = 0; k < 3; ++k) d.Transform[k][3] += origin[k];
      d.InstanceID = n;
      d.InstanceMask = 4;
      d.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE | (thing.two_sided ? D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE : 0);
      d.AccelerationStructure = s.level_trees->GetGPUVirtualAddress() + thing.tree;
      descs[n] = d;
      instances[n++] = {uint32_t(thing.corners / 4), uint32_t(kFromFile) | (thing.two_sided ? kTwoSided : 0u), 0, i};
      s.slot_stands[slot].push_back(i);
    }
  }
  f.instances = n;
  f.slot = slot;
  std::memcpy(s.mapped + ConstantsAt(slot), &c, sizeof c);

  if (!s.passes["lay"]) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = s.root.Get();
    d.VS = {g_rays_screen_vs, sizeof g_rays_screen_vs};
    d.PS = {g_rays_lay_ps, sizeof g_rays_lay_ps};
    D3D12_RENDER_TARGET_BLEND_DESC& blend = d.BlendState.RenderTarget[0];
    blend = {TRUE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_OP_ADD, D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
             D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = target.format;
    d.SampleDesc.Count = 1;
    if (FAILED(s.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&s.passes["lay"])))) return false;
    d.PS = {g_rays_panes_ps, sizeof g_rays_panes_ps};
    s.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&s.passes["panes"]));
  }
  f.depth = depth;
  f.target = target;
  f.trace = true;
  if (usual_place) s.last_usual = s.number;
  s.slot_submission[slot] = cp.GetCurrentSubmission();
  s.done = true;
#ifdef GOWJ_DEV_TOOLS
  if (s.number % 120 == 0) {
    uint64_t verts = 0;
    for (const Build& b : f.builds) verts += b.vertices;
    REXGPU_WARN("RAYS {} glass, {} overlays, camera at {:.0f} {:.0f} {:.0f}", c.glass_count, s.overlays_laid, c.now.eye[0] - c.origin[0], c.now.eye[1] - c.origin[1], c.now.eye[2] - c.origin[2]);
    s.overlays_laid = 0;
    for (const auto& [key, m] : s.meshes)
      if (m->kept && m->kind & kIsGlass) {
        std::string text;
        for (const auto& t : m->textures)
          if (t) text += fmt::format(" {}x{}/{}", t->GetDesc().Width, t->GetDesc().Height, int(t->GetDesc().Format));
        REXGPU_WARN("RAYS pane {}: {} vertices, kind {:X}, unseen {}, frame {}, textures{}", m->pane, m->vertices, m->kind, s.number - m->last_seen, s.number - m->pane_frame, text);
      }
    REXGPU_WARN("RAYS {} standing, {} moving, {} built this frame with {} triangles; dropped {}, waiting {}, known {}", standing, n - standing,
                f.builds.size(), verts / 3, s.dropped, s.waiting, s.meshes.size());
    s.dropped = s.waiting = 0;
  }
#endif
  Finish(cp);
  return true;
}

void RaysBeginFrame(D3D12CommandProcessor& cp) {
#ifdef GOWJ_DEV_TOOLS
  // Settings from a file while the game runs, for pictures of the same moment.
  static uint32_t polls = 0;
  if (++polls % 20 == 0)
    if (FILE* f = std::fopen("gowj_rays.txt", "r")) {
      char name[64], value[64];
      while (std::fscanf(f, "%63s %63s", name, value) == 2) rex::cvar::SetFlagByName(name, value);
      std::fclose(f);
      std::remove("gowj_rays.txt");
    }
#endif
  PathBeginFrame(false);
  if (!Supported(cp) || !s.ok) return;
#ifdef GOWJ_DEV_TOOLS
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  const double gap = std::chrono::duration<double, std::milli>(now - last).count();
  last = now;
  if (gap > 38 && gap < 500)
    REXGPU_WARN("RAYS slow frame {:.1f} ms: notes {:.2f}, trace {:.2f}, kept {} ({} vertices), moving {}, waiting {}, gone {}, gpu {:.2f}", gap, s.note_ms, s.trace_ms,
                s.kept_now, s.kept_vertices, s.moving_last, s.waiting, s.gone, s.gpu_ms);
  s.note_ms = s.trace_ms = 0;
#endif
  if (s.frame) Finish(cp);
  std::erase_if(s.frames, [&](const auto& f) { return cp.GetCompletedSubmission() >= f->submission; });
  // After a loading screen everything is another place.
  s.empty_frames = State().ended_camera.valid ? 0 : s.empty_frames + 1;
  if (s.empty_frames == 20) {
    for (auto& [key, m] : s.meshes) Forget(*m);
    s.meshes.clear();
    s.world = s.world * 747796405u + 1;
  }
  ++s.number;
  s.done = false;
  // Only when it is certain that the light will be traced.
  PathBeginFrame(REXCVAR_GET(gowj_ray_tracing) && REXCVAR_GET(gowj_ray_quality) == "path" && s.past_number + 1 == s.number &&
                 s.slot_submission[s.number % kSlots] <= cp.GetCompletedSubmission());
  s.pane_waits = false;
  for (auto* bits : {s.drawn, s.laid, s.expected}) std::memset(bits, 0, sizeof s.drawn);
  s.panes_drawn = 0;
  s.overlay_ring = (s.overlay_ring + 1) % 4;
  s.overlays[s.overlay_ring].clear();
  s.kept_now = s.kept_vertices = 0;
  // What only passed through is forgotten at once, what stood somewhere is kept for when it is behind the camera.
  for (auto it = s.meshes.begin(); it != s.meshes.end();) {
    Mesh& m = *it->second;
    if (s.number - m.last_seen > (m.kept ? 3600u : 2u)) {
      Forget(m);
      it = s.meshes.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace rex::graphics::d3d12::gowj
