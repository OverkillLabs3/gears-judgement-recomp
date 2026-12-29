// gowj - shaders ahead of time.
//
// The game carries its shaders inside its packages, compressed twice. The list built into this program names the ones
// that are used in play: hashes, the render states they are used with and, for vertex shaders, the few words the console
// fills in from the vertex format. It holds no shader. The code itself is read from the player's own files here and put
// into the runtime's store as if the player had already been everywhere. tools/build_shader_list.py makes the list.

#include "gowj_preload.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <rex/logging.h>

#include "gowj_packages.h"
#include "gowj_pso_library.h"

namespace rex::glue {
namespace {

bool ReadAll(const std::filesystem::path& path, Bytes* out) {
  std::FILE* f = _wfopen(path.c_str(), L"rb");
  if (!f) return false;
  _fseeki64(f, 0, SEEK_END);
  const int64_t size = _ftelli64(f);
  _fseeki64(f, 0, SEEK_SET);
  bool ok = size >= 0 && size < (int64_t(1) << 31);
  if (ok) {
    out->resize(size_t(size));
    ok = std::fread(out->data(), 1, out->size(), f) == out->size();
  }
  std::fclose(f);
  return ok;
}

// ---- the list --------------------------------------------------------------------------

struct Shader {
  uint64_t hash = 0;      // of the code as the runtime sees it
  uint32_t type = 0;      // as in the store: 1 = pixel
  uint32_t words = 0;
  uint32_t patches = 0;   // first of ...
  uint32_t patch_count = 0;
};
struct Patch {
  uint32_t word, value;  // value as the big-endian number
};
struct List {
  uint64_t id = 0;
  uint8_t store_header[8] = {}, pipeline_header[12] = {};
  std::vector<std::string> packages;                    // where the shaders are, the fewest files that hold all of them
  std::unordered_multimap<uint64_t, uint32_t> by_base;  // hash of the code in the game files -> shader
  std::vector<Shader> shaders;
  std::vector<Patch> patches;
  const uint8_t* pipelines = nullptr;  // records of the runtime's own pipeline store, in the order they are met in play
  uint32_t pipeline_count = 0, pipeline_size = 0;
};

bool LoadList(List* list) {
  const HMODULE self = GetModuleHandleW(nullptr);
  const HRSRC r = FindResourceW(self, L"SHADERLIST", MAKEINTRESOURCEW(10));
  const HGLOBAL h = r ? LoadResource(self, r) : nullptr;
  const uint8_t* p = h ? static_cast<const uint8_t*>(LockResource(h)) : nullptr;
  const uint8_t* const end = p ? p + SizeofResource(self, r) : nullptr;
  if (!p || end - p < 64 || std::memcmp(p, "GPL1", 4)) return false;
  list->id = XXH3_64bits(p, size_t(end - p));
  p += 4;
  const auto u32 = [&] {
    uint32_t v = 0;
    if (end - p >= 4) std::memcpy(&v, p, 4);
    p += 4;
    return v;
  };
  const auto u64 = [&] {
    const uint64_t low = u32();
    return low | uint64_t(u32()) << 32;
  };
  std::memcpy(list->store_header, p, 8);
  p += 8;
  std::memcpy(list->pipeline_header, p, 12);
  p += 12;
  const uint32_t packages = u32(), shaders = u32(), patches = u32();
  list->pipeline_count = u32();
  list->pipeline_size = u32();
  for (uint32_t i = 0; i < packages && p < end; ++i) {
    const uint32_t n = *p++;
    if (size_t(end - p) < n) return false;
    list->packages.emplace_back(reinterpret_cast<const char*>(p), n);
    p += n;
  }
  if (uint64_t(end - p) != uint64_t(shaders) * 28 + uint64_t(patches) * 8 + uint64_t(list->pipeline_count) * list->pipeline_size) return false;
  uint32_t first = 0;
  for (uint32_t i = 0; i < shaders; ++i) {
    Shader s;
    s.hash = u64();
    const uint64_t base = u64();
    s.type = u32();
    s.words = u32();
    s.patch_count = u32();
    s.patches = first;
    first += s.patch_count;
    list->by_base.emplace(base, i);
    list->shaders.push_back(s);
  }
  if (first != patches) return false;
  for (uint32_t i = 0; i < patches; ++i) {
    const uint32_t word = u32();
    list->patches.push_back({word, u32()});
  }
  list->pipelines = p;
  return true;
}

// ---- the runtime's store ---------------------------------------------------------------

struct Store {
  std::filesystem::path path;
  std::unordered_set<uint64_t> have;
  bool usable = false;
};

Store OpenShaders(const std::filesystem::path& path, const uint8_t* header) {
  Store s{path, {}, true};
  Bytes b;
  if (!ReadAll(path, &b) || b.size() < 8 || std::memcmp(b.data(), header, 8)) return s;
  for (size_t p = 8; p + 12 <= b.size();) {
    uint64_t hash;
    uint32_t info;
    std::memcpy(&hash, &b[p], 8);
    std::memcpy(&info, &b[p + 8], 4);
    s.have.insert(hash);
    p += 12 + size_t(info & 0x7FFFFFFF) * 4;
  }
  return s;
}

bool Append(const std::filesystem::path& path, const uint8_t* header, size_t header_size, const Bytes& data) {
  Bytes begin(header_size);
  std::FILE* f = _wfopen(path.c_str(), L"rb");
  const bool fits = f && std::fread(begin.data(), 1, header_size, f) == header_size && !std::memcmp(begin.data(), header, header_size);
  if (f) std::fclose(f);
  f = _wfopen(path.c_str(), fits ? L"ab" : L"wb");  // one of an older version is of no use to the runtime either
  if (!f) return false;
  bool ok = fits || std::fwrite(header, 1, header_size, f) == header_size;
  ok = ok && std::fwrite(data.data(), 1, data.size(), f) == data.size();
  return std::fclose(f) == 0 && ok;
}

}  // namespace

void PreloadShaders(const std::filesystem::path& game_root, const std::filesystem::path& cache_root) {
  char off[4];
  if (GetEnvironmentVariableA("GOWJ_PRELOAD", off, sizeof off) && off[0] == '0') return;
  List list;
  if (!LoadList(&list)) {
    REXLOG_WARN("PRELOAD: no shader list in this build");
    return;
  }
  const std::filesystem::path root = cache_root / "shaders" / "shareable", stamp = cache_root / "shaders" / "preload.txt";
  char want[32];
  std::snprintf(want, sizeof want, "%016llx", static_cast<unsigned long long>(list.id));
  Bytes done;
  if (ReadAll(stamp, &done) && std::string(done.begin(), done.end()) == want && std::filesystem::exists(root / "4D530A26.xsh")) return;

  const ULONGLONG start = GetTickCount64();
  std::error_code ec;
  std::filesystem::create_directories(root, ec);
  Store store = OpenShaders(root / "4D530A26.xsh", list.store_header);
  std::unordered_set<uint32_t> missing;
  for (uint32_t i = 0; i < list.shaders.size(); ++i)
    if (!store.have.count(list.shaders[i].hash)) missing.insert(i);
  const size_t wanted = missing.size();
  Bytes shaders;
  std::filesystem::path folder = game_root / "GearGame" / "CookedXbox360";
  std::vector<std::filesystem::path> files;
  for (const std::string& name : list.packages) files.push_back(folder / name);

  size_t unreadable = 0;
  const auto take = [&](const uint8_t* code, size_t size, bool pixel) {
    if (missing.empty()) return;
    const auto [from, to] = list.by_base.equal_range(XXH3_64bits(code, size));
    for (auto it = from; it != to; ++it) {
      const Shader& shader = list.shaders[it->second];
      if (shader.words * 4 != size || shader.type != uint32_t(pixel) || !missing.count(it->second)) continue;
      Bytes ready(code, code + size);
      for (uint32_t i = 0; i < shader.patch_count; ++i) {
        const Patch& patch = list.patches[shader.patches + i];
        if (patch.word >= shader.words) continue;
        for (int k = 0; k < 4; ++k) ready[patch.word * 4 + k] = uint8_t(patch.value >> (24 - k * 8));
      }
      if (XXH3_64bits(ready.data(), ready.size()) != shader.hash) continue;
      const uint32_t info = shader.words | shader.type << 31;
      const size_t at = shaders.size();
      shaders.resize(at + 12);
      std::memcpy(&shaders[at], &shader.hash, 8);
      std::memcpy(&shaders[at + 8], &info, 4);
      shaders.insert(shaders.end(), ready.begin(), ready.end());
      missing.erase(it->second);
    }
  };
  const auto read = [&](const std::vector<std::filesystem::path>& paths) {
    for (size_t i = 0; i < paths.size() && !missing.empty(); ++i) {
      SetProgress(ProgressStep::kReading, uint32_t(i), uint32_t(paths.size()));
      Bytes file;
      if (!ReadAll(paths[i], &file) || !ForEachShader(file, take)) ++unreadable;
    }
  };
  read(files);
  if (!missing.empty()) {
    // Another edition of the game may keep them elsewhere: look through all packages.
    std::vector<std::filesystem::path> rest;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
      if (it->path().extension() == ".xxx" && std::find(files.begin(), files.end(), it->path()) == files.end()) rest.push_back(it->path());
    read(rest);
  }

  // Pipelines whose shaders are all there.
  std::unordered_set<uint64_t> absent;
  for (uint32_t i : missing) absent.insert(list.shaders[i].hash);
  const std::filesystem::path pipelines_path = root / "4D530A26.rtv.d3d12.xpso";
  std::unordered_set<uint64_t> known;
  Bytes old;
  if (ReadAll(pipelines_path, &old) && old.size() >= 12 && !std::memcmp(old.data(), list.pipeline_header, 12)) {
    for (size_t p = 12; p + list.pipeline_size <= old.size(); p += list.pipeline_size) {
      uint64_t hash;
      std::memcpy(&hash, &old[p], 8);
      known.insert(hash);
    }
  }
  Bytes pipelines;
  for (uint32_t i = 0; i < list.pipeline_count; ++i) {
    const uint8_t* p = list.pipelines + size_t(i) * list.pipeline_size;
    uint64_t hash, vertex, pixel;
    std::memcpy(&hash, p, 8);
    std::memcpy(&vertex, p + 8, 8);
    std::memcpy(&pixel, p + 24, 8);
    if (known.count(hash) || absent.count(vertex) || (pixel && absent.count(pixel))) continue;
    pipelines.insert(pipelines.end(), p, p + list.pipeline_size);
  }
  const bool ok = Append(root / "4D530A26.xsh", list.store_header, 8, shaders) && Append(pipelines_path, list.pipeline_header, 12, pipelines);
  if (ok) {
    if (std::FILE* f = _wfopen(stamp.c_str(), L"wb")) {
      std::fputs(want, f);
      std::fclose(f);
    }
  }
  SetProgress(ProgressStep::kNone, 0, 0);
  REXLOG_WARN("PRELOAD: {} of {} missing shaders found in the game files, {} pipelines added, {} packages unreadable, {} ms{}", wanted - missing.size(),
              wanted, pipelines.size() / list.pipeline_size, unreadable, GetTickCount64() - start, ok ? "" : ", NOT SAVED");
}

}  // namespace rex::glue
