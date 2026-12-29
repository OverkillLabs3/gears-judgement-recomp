// gowj - see gowj_level.h.

#include "gowj_level.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>

namespace rex::glue {
namespace {

// Reads the numbers and names of an unpacked package.
class Reader {
 public:
  explicit Reader(const Bytes& b) : b_(b) {}
  size_t at = 0;
  bool good = true;

  uint32_t U32() {
    if (at + 4 > b_.size()) return good = false, 0;
    const uint8_t* p = &b_[at];
    at += 4;
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  }
  float Float() { return std::bit_cast<float>(U32()); }
  uint8_t Byte() { return at < b_.size() ? b_[at++] : (good = false, uint8_t(0)); }
  std::string Text() {
    const int32_t n = int32_t(U32());
    std::string s;
    if (n > 0 && at + size_t(n) <= b_.size()) s.assign(reinterpret_cast<const char*>(&b_[at]), size_t(n) - 1);
    at += n >= 0 ? size_t(n) : size_t(-int64_t(n)) * 2;
    return s;
  }

 private:
  const Bytes& b_;
};

float Linear(uint8_t c) { return std::pow(c / 255.0f, 2.2f); }

// The tables of a package.
struct Package {
  struct Object {
    int32_t type;
    uint32_t name;
    size_t at, size;
  };
  std::vector<std::string> names;
  std::vector<std::string_view> classes;  // of the imports
  std::vector<Object> objects;
  bool good = false;

  explicit Package(const Bytes& b) {
    Reader r(b);
    r.U32();
    r.U32();
    r.U32();
    r.Text();
    r.U32();
    const uint32_t name_count = r.U32(), names_at = r.U32(), object_count = r.U32(), objects_at = r.U32(), import_count = r.U32(), imports_at = r.U32();
    if (!r.good || name_count > (1u << 20) || object_count > (1u << 22) || import_count > (1u << 20)) return;
    names.resize(name_count);
    r.at = names_at;
    for (auto& n : names) {
      n = r.Text();
      r.at += 8;
    }
    classes.resize(import_count);
    for (uint32_t i = 0; i < import_count && r.good; ++i) {
      r.at = size_t(imports_at) + size_t(i) * 28 + 20;
      classes[i] = Name(r.U32());
    }
    r.at = objects_at;
    objects.resize(object_count);
    for (Object& o : objects) {
      o.type = int32_t(r.U32());
      r.at += 8;
      o.name = r.U32();
      r.at += 16;
      o.size = r.U32();
      o.at = r.U32();
      r.U32();
      const uint32_t more = r.U32();
      r.at += size_t(more) * 4 + 20;
      if (!r.good || o.at + o.size > b.size()) return;
    }
    good = r.good;
  }
  std::string_view Name(uint32_t i) const { return i < names.size() ? std::string_view(names[i]) : std::string_view(); }
  std::string_view Class(const Object& o) const { return o.type < 0 && size_t(-int64_t(o.type)) <= classes.size() ? classes[-o.type - 1] : std::string_view(); }
};

// Where the list of properties of an object starts: after a few numbers of its own, at the first place that reads as one.
size_t FindList(const Bytes& b, const Package& p, size_t from, size_t end) {
  Reader r(b);
  for (size_t s = from; s < from + 64 && s + 24 < end; s += 2) {
    r.at = s + 8;
    if (p.Name(r.U32()).ends_with("Property") && r.U32() == 0) return s;
  }
  return 0;
}

// Calls use(name, kind, reader at the value, bytes of the value) for each property. Returns where the list ends.
template <typename F>
size_t ForEachProperty(const Bytes& b, const Package& p, size_t list, size_t end, const F& use) {
  Reader r(b);
  r.at = list;
  for (int k = 0; k < 256 && r.good && r.at + 8 <= end; ++k) {
    const std::string_view key = p.Name(r.U32());
    r.U32();
    if (key.empty() || key == "None") return r.at;
    const std::string_view kind = p.Name(r.U32());
    r.U32();
    const uint32_t bytes = r.U32();
    r.U32();
    if (kind == "StructProperty" || kind == "ByteProperty") r.at += 8;
    const size_t value = r.at;
    use(key, kind, r, bytes);
    r.at = value + (kind == "BoolProperty" ? 1 : bytes);
  }
  return r.at;
}

void ReadLamps(const Bytes& package, const Package& p, std::vector<Lamp>* lamps) {
  // Which of the classes from other packages are lamps.
  std::vector<int8_t> kinds(p.classes.size(), -1);
  std::vector<bool> has_map(p.classes.size());
  for (size_t i = 0; i < p.classes.size(); ++i) {
    const std::string_view n = p.classes[i];
    if (n == "WorldInfo") kinds[i] = kSurroundings;
    if (!n.ends_with("LightComponent")) continue;
    if (n.find("Environment") != n.npos) continue;
    has_map[i] = n.starts_with("Dominant");
    kinds[i] = n.find("Point") != n.npos ? kPointLamp : n.find("Spot") != n.npos ? kSpotLamp : n.find("Directional") != n.npos ? kSunLamp : n.find("Sky") != n.npos ? kSkyLamp : -1;
  }
  for (const Package::Object& o : p.objects) {
    if (o.type >= 0 || size_t(-int64_t(o.type)) > kinds.size() || kinds[-o.type - 1] < 0) continue;
    const size_t from = o.at, size = o.size;
    Reader r(package);

    // What is not in the package has the value of its class.
    Lamp lamp = {};
    lamp.kind = LampKind(kinds[-o.type - 1]);
    float sky = 1.0f, sun_sky = 1.0f, boost = 1.0f, sky_colour[3] = {}, sun_colour[3] = {}, below = 20.0f;
    float brightness = 1.0f, inner = 0.0f, outer = 44.0f, lower_brightness = 0.0f, lower[3] = {1, 1, 1}, matrix[16] = {}, shift[3] = {};
    lamp.radius = 1024.0f;
    lamp.falloff = 2.0f;
    lamp.bounce = 1.0f;
    for (float& c : lamp.light) c = 1.0f;
    bool placed = false;
    // The main light of a level has a shadow map in front.
    size_t start = from;
    if (has_map[-o.type - 1]) {
      r.at = from;
      start = from + 4 + size_t(r.U32()) * 2;
    }
    const size_t list = FindList(package, p, start, from + size);
    if (!list) continue;
    r.at = list;
    size_t inner_end = 0;  // of a list inside a property
    for (int k = 0; k < 64 && r.good && r.at + 8 <= from + size; ++k) {
      const std::string_view key = p.Name(r.U32());
      r.U32();
      if (key == "None" && inner_end) {
        r.at = inner_end;
        inner_end = 0;
        continue;
      }
      if (key.empty() || key == "None") break;
      const std::string_view kind = p.Name(r.U32());
      r.U32();
      const uint32_t bytes = r.U32();
      r.U32();
      if (kind == "StructProperty" || kind == "ByteProperty") r.at += 8;
      const size_t value = r.at;
      if (key == "DominantLightShadowInfo" || key == "LightmassSettings" || key == "LightingChannels") {
        inner_end = value + bytes;
        continue;
      }
      const auto colour = [&](float* to) {
        const uint8_t blue = r.Byte(), green = r.Byte(), red = r.Byte();
        to[0] = Linear(red);
        to[1] = Linear(green);
        to[2] = Linear(blue);
      };
      if (key == "EnvironmentColor") colour(sky_colour);
      else if (key == "EnvironmentSunColor") colour(sun_colour);
      else if (key == "EnvironmentIntensity") sky = r.Float();
      else if (key == "EnvironmentSunIntensity") sun_sky = r.Float();
      else if (key == "EnvironmentLightTerminatorAngle") below = r.Float();
      else if (key == "DiffuseBoost") boost = r.Float();
      else if (key == "Radius") lamp.radius = r.Float();
      else if (key == "Brightness") brightness = r.Float();
      else if (key == "IndirectLightingScale") lamp.bounce = r.Float();
      else if (key == "FalloffExponent") lamp.falloff = r.Float();
      else if (key == "InnerConeAngle") inner = r.Float();
      else if (key == "OuterConeAngle") outer = r.Float();
      else if (key == "LightColor") colour(lamp.light);
      else if (key == "LowerColor") colour(lower);
      else if (key == "LowerBrightness") lower_brightness = r.Float();
      else if (key == "Translation") for (float& s : shift) s = r.Float();
      else if (key == "CachedParentToWorld" || (key == "LightToWorld" && !placed)) {
        for (int row = 0; row < 4; ++row)
          for (int column : {3, 0, 1, 2}) matrix[row * 4 + column] = r.Float();
        // A light looks along the first axis of what it hangs on, and along the third of its own.
        if (key == "LightToWorld") std::memcpy(matrix, matrix + 8, 12);
        placed = r.good;
      } else if (key == "bEnabled" && !r.Byte()) lamp.flags |= kLampOff;
      else if ((key == "CastShadows" || key == "CastStaticShadows") && !r.Byte()) lamp.flags |= kLampNoShadow;
      else if (key == "Static" && !r.Byte()) lamp.flags |= kLampNotRooms;
      else if ((key == "CompositeDynamic" || key == "bAllowCompositingIntoDLE") && !r.Byte()) lamp.flags |= kLampNotPeople;
      else if (key == "bHasLightEverBeenBuiltIntoLightMap" && r.Byte()) lamp.flags |= kLampBaked;
      r.at = value + (kind == "BoolProperty" ? 1 : bytes);
    }
    if (!r.good) return;
    if (lamp.kind == kSurroundings) {
      if (!(sky_colour[0] + sky_colour[1] + sky_colour[2] + sun_colour[0] + sun_colour[1] + sun_colour[2] > 0) && boost == 1.0f) continue;
      for (int a = 0; a < 3; ++a) {
        lamp.light[a] = sky_colour[a] * sky;
        lamp.direction[a] = sun_colour[a] * sun_sky;
      }
      lamp.falloff = below;
      lamp.cos_inner = boost;
      lamp.flags = 0;
      lamps->push_back(lamp);
      continue;
    }
    if (!placed && lamp.kind != kSkyLamp) continue;
    for (int a = 0; a < 3; ++a) {
      lamp.place[a] = matrix[12 + a] + shift[0] * matrix[a] + shift[1] * matrix[4 + a] + shift[2] * matrix[8 + a];
      lamp.direction[a] = matrix[a];
      lamp.light[a] *= brightness;
    }
    const float length = std::sqrt(lamp.direction[0] * lamp.direction[0] + lamp.direction[1] * lamp.direction[1] + lamp.direction[2] * lamp.direction[2]);
    if (length > 0) for (float& d : lamp.direction) d /= length;
    if (lamp.kind == kSkyLamp) for (int a = 0; a < 3; ++a) lamp.direction[a] = lower[a] * lower_brightness;
    constexpr float kDegree = 0.017453292f;
    lamp.cos_outer = std::cos(std::fmin(std::fmax(outer, 0.0f), 89.0f) * kDegree);
    lamp.cos_inner = std::cos(std::fmin(std::fmax(inner, 0.0f), 89.0f) * kDegree);
    if (lamp.cos_inner < lamp.cos_outer + 1e-3f) lamp.cos_inner = lamp.cos_outer + 1e-3f;
    lamps->push_back(lamp);
  }
}

// Whether nothing can be seen through a material, and whether it is there from both sides.
struct Look {
  bool solid = true, two_sided = false;
};
Look LookOf(const Bytes& b, const Package& p, int32_t object, std::map<int32_t, Look>& known, int depth = 0) {
  if (object <= 0 || size_t(object) > p.objects.size() || depth > 8) return {};
  if (const auto it = known.find(object); it != known.end()) return it->second;
  const Package::Object& o = p.objects[object - 1];
  Look look;
  int32_t parent = 0;
  if (const size_t list = FindList(b, p, o.at, o.at + o.size))
    ForEachProperty(b, p, list, o.at + o.size, [&](std::string_view key, std::string_view, Reader& r, uint32_t) {
      if (key == "BlendMode") look.solid = p.Name(r.U32()) == "BLEND_Opaque";
      else if (key == "TwoSided") look.two_sided = r.Byte() != 0;
      else if (key == "Parent") parent = int32_t(r.U32());
    });
  if (parent) look = LookOf(b, p, parent, known, depth + 1);
  known[object] = look;
  return look;
}

struct Part {
  uint32_t first, triangles;
  bool shadow;
};

// The corners and triangles of a mesh, at its finest.
bool ReadMesh(const Bytes& b, const Package::Object& o, std::vector<float>* places, std::vector<uint16_t>* indices, std::vector<Part>* parts) {
  const size_t end = o.at + o.size;
  const auto u32 = [&](size_t at) { return uint32_t(b[at]) << 24 | uint32_t(b[at + 1]) << 16 | uint32_t(b[at + 2]) << 8 | b[at + 3]; };
  // Twelve bytes for each of so many corners, said twice.
  size_t at = 0;
  uint32_t count = 0;
  for (size_t s = o.at; s + 16 < end && !at; ++s) {
    if (u32(s) != 12) continue;
    count = u32(s + 4);
    if (count >= 3 && count < 65536 && u32(s + 8) == 12 && u32(s + 12) == count && s + 16 + size_t(count) * 12 <= end) at = s;
  }
  if (!at) return false;
  Reader r(b);
  r.at = at + 16;
  places->resize(size_t(count) * 3);
  for (float& f : *places) f = r.Float();
  // In front of them, the parts of the mesh with their materials.
  parts->clear();
  for (uint32_t n = 1; n <= 32 && parts->empty(); ++n)
    for (size_t back = 4 + size_t(n) * 45; back <= 4 + size_t(n) * (45 + 8 * 8) && at >= o.at + back; back += 8) {
      r.at = at - back;
      if (r.U32() != n) continue;
      std::vector<Part> found;
      for (uint32_t i = 0; i < n && r.at < at; ++i) {
        r.at += 12;
        Part part;
        part.shadow = r.U32() != 0;
        part.first = r.U32();
        part.triangles = r.U32();
        r.at += 12;
        const uint32_t pieces = r.U32();
        if (pieces > 64) break;
        r.at += size_t(pieces) * 8 + 1;
        found.push_back(part);
      }
      if (r.at == at && found.size() == n) {
        *parts = std::move(found);
        break;
      }
    }
  for (size_t s = r.at = at + 16 + size_t(count) * 12; s + 14 < end; ++s) {
    if (u32(s) != 2) continue;
    const uint32_t n = u32(s + 4);
    if (n < 3 || n % 3 || s + 8 + size_t(n) * 2 > end) continue;
    indices->resize(n);
    bool fits = true;
    for (uint32_t i = 0; i < n && fits; ++i) fits = ((*indices)[i] = uint16_t(b[s + 8 + i * 2] << 8 | b[s + 9 + i * 2])) < count;
    if (fits) return true;
  }
  return false;
}

void ReadScenery(const Bytes& b, const Package& p, Level* level) {
  struct Thing {
    int32_t mesh = 0;
    float scale[3] = {1, 1, 1};
    std::vector<int32_t> materials;
    bool there = true;
  };
  std::map<int32_t, Thing> things;
  std::map<int32_t, Look> looks;
  std::map<std::vector<int32_t>, uint32_t> made;
  std::map<int32_t, std::unique_ptr<std::tuple<std::vector<float>, std::vector<uint16_t>, std::vector<Part>>>> meshes;
  for (size_t i = 0; i < p.objects.size(); ++i) {
    const Package::Object& o = p.objects[i];
    if (p.Class(o) != "StaticMeshComponent") continue;
    const size_t list = FindList(b, p, o.at, o.at + o.size);
    if (!list) continue;
    Thing& t = things[int32_t(i) + 1];
    float all = 1.0f;
    ForEachProperty(b, p, list, o.at + o.size, [&](std::string_view key, std::string_view, Reader& r, uint32_t) {
      if (key == "StaticMesh") t.mesh = int32_t(r.U32());
      else if (key == "Scale3D") for (float& s : t.scale) s = r.Float();
      else if (key == "Scale") all = r.Float();
      else if (key == "Materials") {
        t.materials.resize(std::min(r.U32(), 64u));
        for (int32_t& m : t.materials) m = int32_t(r.U32());
      } else if ((key == "HiddenGame" && r.Byte()) || (key == "CastShadow" && !r.Byte())) t.there = false;
    });
    for (float& s : t.scale) s *= all;
  }
  for (const Package::Object& o : p.objects) {
    if (p.Class(o) != "StaticMeshCollectionActor") continue;
    const size_t end = o.at + o.size, list = FindList(b, p, o.at, end);
    if (!list) continue;
    std::vector<int32_t> members;
    size_t at = ForEachProperty(b, p, list, end, [&](std::string_view key, std::string_view, Reader& r, uint32_t) {
      if (key != "StaticMeshComponents") return;
      members.resize(std::min(r.U32(), 100000u));
      for (int32_t& m : members) m = int32_t(r.U32());
    });
    if (at + members.size() * 64 > end) continue;
    Reader r(b);
    for (const int32_t member : members) {
      float m[16];
      r.at = at;
      for (float& f : m) f = r.Float();
      at += 64;
      const auto it = things.find(member);
      if (it == things.end() || !it->second.there || it->second.mesh <= 0 || size_t(it->second.mesh) > p.objects.size()) continue;
      const Thing& t = it->second;
      std::vector<int32_t> key = {t.mesh};
      auto& mesh = meshes[t.mesh];
      if (!mesh) {
        mesh = std::make_unique<std::tuple<std::vector<float>, std::vector<uint16_t>, std::vector<Part>>>();
        auto& [places, indices, parts] = *mesh;
        if (!ReadMesh(b, p.objects[t.mesh - 1], &places, &indices, &parts)) indices.clear();
        if (parts.empty()) parts.push_back({0, uint32_t(indices.size() / 3), true});
      }
      const auto& [places, indices, parts] = *mesh;
      if (indices.empty()) continue;
      bool two_sided = false;
      for (size_t i = 0; i < parts.size(); ++i) {
        const Look look = LookOf(b, p, i < t.materials.size() ? t.materials[i] : 0, looks);
        key.push_back(look.solid && parts[i].shadow);
        two_sided |= look.two_sided;
      }
      key.push_back(two_sided);
      const auto [slot, fresh] = made.try_emplace(key, uint32_t(level->scenery.size()));
      if (fresh) {
        Scenery s;
        s.two_sided = two_sided;
        for (size_t i = 0; i < parts.size(); ++i) {
          if (!key[i + 1]) continue;
          for (size_t k = parts[i].first; k < parts[i].first + size_t(parts[i].triangles) * 3 && k < indices.size(); ++k)
            for (int a = 0; a < 3; ++a) s.corners.push_back(places[size_t(indices[k]) * 3 + a]);
        }
        s.corners.resize(s.corners.size() / 9 * 9);
        level->scenery.push_back(std::move(s));
      }
      if (level->scenery[slot->second].corners.empty()) continue;
      Placed placed;
      placed.scenery = slot->second;
      for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) placed.rows[row][column] = m[column * 4 + row] * t.scale[column];
        placed.rows[row][3] = m[12 + row];
      }
      level->placed.push_back(placed);
    }
  }
}

}  // namespace

void ReadLevel(const Bytes& package, Level* level) {
  const Package p(package);
  if (!p.good) return;
  ReadLamps(package, p, &level->lamps);
  ReadScenery(package, p, level);
}

}  // namespace rex::glue
