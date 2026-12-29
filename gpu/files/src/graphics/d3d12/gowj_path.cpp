#include <rex/graphics/d3d12/gowj_path.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/graphics/d3d12/gowj_ucode.h>
#include <rex/graphics/registers.h>
#include <rex/logging.h>

#include <xxhash.h>



namespace rex::graphics::d3d12::gowj {
namespace {

// A shader that draws a surface with the light of the level. Made by tools/build_light_slots.py.
enum Way : uint8_t { kTexture, kVertex, kHarmonics, kOneLamp, kSeveral, kNothing };
constexpr uint8_t kNone = 255;
constexpr uint32_t kNoTexture = UINT32_MAX - 2;
// The even light: so weak that a brighter pixel can only glow by itself. The shaders know the number as well.
constexpr float kEven = 1.0f / 1024.0f;
struct Entry {
  uint64_t shader;
  uint64_t light;      // its constants that hold light, a bit for each
  uint8_t sky[2];      // constants with the light from above and from below
  uint8_t way;
  uint8_t textures;    // the first of its two lightmaps
  uint8_t first;       // the first constant of the light's own
  uint8_t harmonics;   // the first of seven
  uint8_t is_vertex;
  uint8_t shadowed;    // the sun is not in its lightmap
};
static_assert(sizeof(Entry) == 24);

std::atomic<const void*> g_slots{nullptr};
std::atomic<size_t> g_slot_bytes{0};

const std::vector<Entry>& Table() {
  static std::vector<Entry> table;
  if (table.empty() && g_slots) {
    table.resize(g_slot_bytes / sizeof(Entry));
    std::memcpy(table.data(), g_slots, table.size() * sizeof(Entry));
    REXGPU_INFO("GOWJ path: {} surface shaders known", table.size());
  }
  return table;
}

const Entry* Find(uint64_t shader) {
  const auto& t = Table();
  const auto it = std::lower_bound(t.begin(), t.end(), shader, [](const Entry& e, uint64_t s) { return e.shader < s; });
  return it != t.end() && it->shader == shader ? &*it : nullptr;
}

// How brightly characters are painted. Measured in several places: on the whole they are as bright as the game shows them.
constexpr float kPerson = 0.45f;
// The light from everywhere shows a character this much brighter than a lamp or the sky do. Measured, too.
constexpr float kLampToAround = 8.0f, kSkyToAround = 10.0f;

// Vertex shaders are in the table by what linking leaves as it is.
const Entry* FindVertex(const Shader& shader) {
  static std::unordered_map<uint64_t, const Entry*> known;
  const auto [it, is_new] = known.try_emplace(shader.ucode_data_hash(), nullptr);
  if (is_new) {
    std::vector<uint32_t> code = shader.ucode_data();
    ClearLinked(code);
    it->second = Find(XXH3_64bits(code.data(), code.size() * sizeof(uint32_t)));
  }
  return it->second;
}

bool g_frame = false;
std::atomic<bool> g_lit{false};

std::mutex g_level_mutex;
std::unique_ptr<PathLevel> g_level;
std::vector<LevelLamp> g_lamps;
std::deque<std::unique_ptr<PathChunk>> g_chunks;

constexpr float kCell = 384.0f;  // of the grid that knows the lamps near a place
constexpr uint32_t kLampsPerCell = 48;

uint32_t Mix(uint32_t x) {
  x = x * 747796405u + 2891336453u;
  x = ((x >> ((x >> 28) + 4)) ^ x) * 277803737u;
  return (x >> 22) ^ x;
}

// The buffer: how many cells the table has, where the lists are, where the lamps are, how many suns, skies and lamps there
// are, and which of the lamps stands for what surrounds the level; then the table with a
// key, a place in the lists and a length for each cell; the lists; the lamps, the suns first and the skies next.
std::unique_ptr<PathLevel> Arrange(std::vector<LevelLamp> lamps) {
  // Some are off at the start, and some only light the people in films.
  std::erase_if(lamps, [](const LevelLamp& l) {
    return l.kind != 4 && ((l.flags & 4) != 0 || (l.flags & 9) == 9 || !(l.light[0] + l.light[1] + l.light[2] + (l.kind == 3 ? l.direction[0] + l.direction[1] + l.direction[2] : 0.0f) > 1e-4f));
  });
  LevelLamp around = {};
  around.cos_inner = 1.0f;
  for (const LevelLamp& l : lamps)
    if (l.kind == 4) around = l;
  std::erase_if(lamps, [](const LevelLamp& l) { return l.kind == 4; });
  const auto rank = [](const LevelLamp& l) { return l.kind == 2 ? 0 : l.kind == 3 ? 1 : 2; };
  std::stable_sort(lamps.begin(), lamps.end(), [&](const LevelLamp& a, const LevelLamp& b) { return rank(a) < rank(b); });
  std::map<std::array<int, 3>, std::vector<std::pair<float, uint32_t>>> cells;
  uint32_t suns = 0, skies = 0;
  for (uint32_t i = 0; i < lamps.size(); ++i) {
    const LevelLamp& l = lamps[i];
    suns += l.kind == 2;
    skies += l.kind == 3;
    if (l.kind >= 2 || !(l.radius > 1) || l.radius > 30000) continue;
    int low[3], high[3];
    for (int a = 0; a < 3; ++a) {
      low[a] = int(std::floor((l.place[a] - l.radius) / kCell));
      high[a] = int(std::floor((l.place[a] + l.radius) / kCell));
    }
    if (int64_t(high[0] - low[0] + 1) * (high[1] - low[1] + 1) * (high[2] - low[2] + 1) > 200000) continue;
    const float light = l.light[0] * 0.2126f + l.light[1] * 0.7152f + l.light[2] * 0.0722f;
    for (int x = low[0]; x <= high[0]; ++x)
      for (int y = low[1]; y <= high[1]; ++y)
        for (int z = low[2]; z <= high[2]; ++z) {
          const int cell[3] = {x, y, z};
          float d2 = 0;
          for (int a = 0; a < 3; ++a) {
            const float near = std::clamp(l.place[a], cell[a] * kCell, (cell[a] + 1) * kCell) - l.place[a];
            d2 += near * near;
          }
          const float left = 1.0f - d2 / (l.radius * l.radius);
          if (left <= 0) continue;
          const float most = light * std::pow(left, l.falloff);
          if (most > 0.002f) cells[{x, y, z}].emplace_back(most, i);
        }
  }
  uint32_t size = 64;
  while (size < cells.size() * 2) size *= 2;
  auto level = std::make_unique<PathLevel>();
  std::vector<uint32_t> table(size * 4), lists;
  for (auto& [cell, list] : cells) {
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    if (list.size() > kLampsPerCell) list.resize(kLampsPerCell);
    const uint32_t h = Mix(uint32_t(cell[0]) + Mix(uint32_t(cell[1]) + Mix(uint32_t(cell[2]))));
    uint32_t at = h & (size - 1);
    while (table[at * 4 + 3]) at = (at + 1) & (size - 1);
    table[at * 4] = Mix(h ^ uint32_t(cell[0]) * 73856093u ^ uint32_t(cell[1]) * 19349663u ^ uint32_t(cell[2]) * 83492791u) | 1;
    table[at * 4 + 1] = uint32_t(lists.size());
    table[at * 4 + 2] = uint32_t(list.size());
    table[at * 4 + 3] = 1;
    for (const auto& [most, lamp] : list) lists.push_back(lamp);
  }
  auto& w = level->words;
  w = {size, 8 + size * 4, 8 + size * 4 + uint32_t(lists.size()), suns, skies, uint32_t(lamps.size()), uint32_t(lamps.size()), 0};
  lamps.push_back(around);
  w.insert(w.end(), table.begin(), table.end());
  w.insert(w.end(), lists.begin(), lists.end());
  const size_t at = w.size();
  w.resize(at + lamps.size() * sizeof(LevelLamp) / 4);
  std::memcpy(w.data() + at, lamps.data(), lamps.size() * sizeof(LevelLamp));
  level->lamps = uint32_t(lamps.size());
  REXGPU_WARN("GOWJ path: {} lamps, {} suns, {} skies, {} cells, {} in their lists", lamps.size(), suns, skies, cells.size(), lists.size());
  return level;
}

}  // namespace

void PathAdd(std::unique_ptr<PathChunk> chunk) {
  std::lock_guard lock(g_level_mutex);
  if (chunk->first) {
    g_lamps.clear();
    g_lit = false;
  }
  if (chunk->first || !chunk->lamps.empty()) {
    g_lamps.insert(g_lamps.end(), chunk->lamps.begin(), chunk->lamps.end());
    g_level = Arrange(g_lamps);
    if (g_level->lamps >= 4 || g_level->words[3]) g_lit = true;
  }
  g_chunks.push_back(std::move(chunk));
}

std::unique_ptr<PathChunk> PathTakeChunk() {
  std::lock_guard lock(g_level_mutex);
  if (g_chunks.empty()) return nullptr;
  auto chunk = std::move(g_chunks.front());
  g_chunks.pop_front();
  return chunk;
}

std::unique_ptr<PathLevel> PathTakeLevel() {
  std::lock_guard lock(g_level_mutex);
  return std::move(g_level);
}

bool PathFrame() { return g_frame; }
void PathBeginFrame(bool ready) {
  // Without lamps it would only get dark: the title screen, and a level that has not been read yet.
  g_frame = ready && g_lit && !Table().empty();
}

WithoutLight::~WithoutLight() {
  for (uint32_t i = 0; i < count_; ++i) std::memcpy(&regs_.values[XE_GPU_REG_SHADER_CONSTANT_000_X + saved_[i].constant * 4], saved_[i].words, 16);
  if (count_) vertex_current_ = pixel_current_ = false;
  if (white_ != kNoTexture) {
    white_ = kNoTexture;
    textures_current_ = false;
  }
}

void WithoutLight::Set(uint32_t constant, float value, bool rgb_only) {
  if (count_ >= std::size(saved_)) return;
  uint32_t* at = &regs_.values[XE_GPU_REG_SHADER_CONSTANT_000_X + constant * 4];
  saved_[count_].constant = constant;
  std::memcpy(saved_[count_++].words, at, 16);
  for (int i = 0; i < (rgb_only ? 3 : 4); ++i) at[i] = std::bit_cast<uint32_t>(value);
}

bool WithoutLight::Apply(const Shader& vertex_shader, uint64_t pixel_shader, bool dark, bool later) {
  const Entry* p = Find(pixel_shader);
  may_glow_ = true;  // what is not known keeps its light, as if it was its own
  if (!p || p->is_vertex) return false;
  for (uint64_t left = p->light; left; left &= left - 1) Set(256 + std::countr_zero(left), 0.0f, false);
  if (dark || later) {
    blank_ = !dark;
    if (p->sky[0] != kNone)
      for (const uint8_t c : p->sky) Set(256 + c, 0.0f, false);
    vertex_current_ = pixel_current_ = false;
    return true;
  }
  const bool person = vertex_shader.constant_register_map().float_dynamic_addressing;
  if (p->way == kTexture && p->textures != kNone) {
    white_ = p->textures;
    textures_current_ = false;
    for (int i = 0; i < 2 && p->first != kNone; ++i) {
      // What the shader reads is multiplied by the exponent of the texture, also when it is white.
      const int exponent = regs_.GetTextureFetch(p->textures + i).exp_adjust;
      const float value = std::ldexp(i ? 1.0f : kEven, -exponent);
      for (int k = 0; k < 4; ++k) regs_.values[XE_GPU_REG_SHADER_CONSTANT_000_X + (256 + p->first + i) * 4 + k] = std::bit_cast<uint32_t>(value);
    }
  }
  if (p->harmonics != kNone) {
    // Ambient light as spherical harmonics. The first constant is what arrives from everywhere, the others are directions.
    constexpr float kOne = 3.5449077f;  // one over the value of the first function
    for (int i = 0; i < 3; ++i) regs_.values[XE_GPU_REG_SHADER_CONSTANT_000_X + (256 + p->harmonics) * 4 + i] = std::bit_cast<uint32_t>(kOne * kEven * (person ? kPerson : 1.0f));
  } else if (p->sky[0] != kNone) {
    for (const uint8_t c : p->sky) {
      Set(256 + c, kEven * (person ? kSkyToAround * kPerson : 1.0f), true);
      regs_.values[XE_GPU_REG_SHADER_CONSTANT_000_X + (256 + c) * 4 + 3] = 0;  // how much it glistens
    }
  }
  const Entry* v = FindVertex(vertex_shader);
  lit_vertices_ = v && v->is_vertex && v->way == kVertex;
  if (lit_vertices_)
    for (uint64_t left = v->light, first = 1; left; left &= left - 1, first = 0) Set(std::countr_zero(left), first ? kEven : 1.0f, false);
  surrounded_ = p->harmonics != kNone;
  unlit_ = p->way == kNothing && p->sky[0] == kNone;
  blank_ = p->way == kOneLamp && p->sky[0] == kNone && p->harmonics == kNone;
  if (blank_ && p->first != kNone && v && v->is_vertex && v->way == kOneLamp && v->first != kNone) {
    // Its one lamp is held by the viewer instead: that shows the material as the game paints it.
    float* values = reinterpret_cast<float*>(&regs_.values[XE_GPU_REG_SHADER_CONSTANT_000_X]);
    const float back[3] = {-values[3], -values[7], -values[11]};
    float* stands = values + v->first * 4;
    Set(v->first, 0.0f, true);
    std::copy_n(back, 3, stands);
    std::fill_n(values + (256 + p->first) * 4, 3, kEven * (person ? kLampToAround * kPerson : 1.0f));
    blank_ = false;
    held_lamp_ = true;
  }
  vertex_current_ = pixel_current_ = false;
  return true;
}

WhiteVertices::WhiteVertices(RegisterFile& regs, const std::vector<Shader::VertexBinding>& bindings, uint32_t address, uint32_t bytes, bool& current)
    : regs_(regs), current_(current) {
  for (const auto& b : bindings) {
    // Two colours and nothing else.
    if (b.stride_words != 2 || b.attributes.empty()) continue;
    bool colours = true;
    for (const auto& a : b.attributes) colours &= a.fetch_instr.attributes.data_format == xenos::VertexFormat::k_8_8_8_8;
    if (!colours) continue;
    at_ = XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + b.fetch_constant * 2;
    std::memcpy(saved_, &regs_.values[at_], sizeof saved_);
    auto fetch = regs_.GetVertexFetch(b.fetch_constant);
    fetch.address = address >> 2;
    fetch.size = std::min(uint32_t(fetch.size), bytes >> 2);
    regs_.values[at_] = fetch.dword_0;
    regs_.values[at_ + 1] = fetch.dword_1;
    current_ = false;
    return;
  }
}

WhiteVertices::~WhiteVertices() {
  if (!at_) return;
  std::memcpy(&regs_.values[at_], saved_, sizeof saved_);
  current_ = false;
}

}  // namespace rex::graphics::d3d12::gowj

// ---- from the program, see src/gowj_level_feed.cpp ----

extern "C" __declspec(dllexport) void gowj_path_shaders(const void* slots, size_t bytes) {
  using namespace rex::graphics::d3d12::gowj;
  g_slot_bytes = bytes;
  g_slots = slots;
}

extern "C" __declspec(dllexport) void gowj_path_add(bool first, const void* lamps, uint32_t lamp_count, const float* const* corners, const uint32_t* corner_counts,
                                                    const uint8_t* two_sided, uint32_t things, const void* placed, uint32_t placed_count) {
  using namespace rex::graphics::d3d12::gowj;
  auto chunk = std::make_unique<PathChunk>();
  chunk->first = first;
  const auto* l = static_cast<const LevelLamp*>(lamps);
  chunk->lamps.assign(l, l + lamp_count);
  chunk->scenery.resize(things);
  for (uint32_t i = 0; i < things; ++i) {
    chunk->scenery[i].corners.assign(corners[i], corners[i] + corner_counts[i]);
    chunk->scenery[i].two_sided = two_sided[i];
  }
  const auto* p = static_cast<const LevelPlaced*>(placed);
  chunk->placed.assign(p, p + placed_count);
  PathAdd(std::move(chunk));
}
