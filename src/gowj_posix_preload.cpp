// gowj - shaders ahead of time outside Windows: the part of the program.
//
// The same list as in gowj_preload.cpp, which explains it. Here the shaders and the render states go to one file,
// cache/shaders/prepare.bin, and the Vulkan renderer (gowj_prepare.cpp in the runtime) compiles them beside the game.

#ifndef _WIN32

#include "gowj_preload.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <rex/logging.h>

#include "gowj_packages.h"

// src/shader_list.bin, put into the program by the assembler.
#ifdef __APPLE__
#define GOWJ_SYMBOL(name) "_" name
__asm__(".section __DATA,__const\n");
#else
#define GOWJ_SYMBOL(name) name
__asm__(".section .rodata\n");
#endif
__asm__(".balign 16\n"
        ".globl " GOWJ_SYMBOL("gowj_shader_list") "\n" GOWJ_SYMBOL("gowj_shader_list") ":\n"
        ".incbin \"" GOWJ_SHADER_LIST "\"\n"
        ".globl " GOWJ_SYMBOL("gowj_shader_list_end") "\n" GOWJ_SYMBOL("gowj_shader_list_end") ":\n"
        ".byte 0\n.text\n");
extern "C" const uint8_t gowj_shader_list[], gowj_shader_list_end[];

namespace rex::glue {
namespace {

bool ReadAll(const std::filesystem::path& path, Bytes* out) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::error_code ec;
  const uint64_t size = std::filesystem::file_size(path, ec);
  bool ok = !ec && size < (uint64_t(1) << 31);
  if (ok) {
    out->resize(size_t(size));
    ok = std::fread(out->data(), 1, out->size(), f) == out->size();
  }
  std::fclose(f);
  return ok;
}

struct Shader {
  uint64_t hash = 0;
  uint32_t type = 0, words = 0, patches = 0, patch_count = 0;
};

class Reader {
 public:
  Reader(const uint8_t* p, const uint8_t* end) : p_(p), end_(end) {}
  uint32_t U32() {
    uint32_t v = 0;
    if (Left() >= 4) std::memcpy(&v, p_, 4);
    Skip(4);
    return v;
  }
  uint64_t U64() {
    const uint64_t low = U32();
    return low | uint64_t(U32()) << 32;
  }
  void Skip(size_t n) { p_ += std::min(n, Left()); }
  size_t Left() const { return size_t(end_ - p_); }
  const uint8_t* At() const { return p_; }

 private:
  const uint8_t *p_, *end_;
};

void Add(std::vector<uint32_t>* out, const void* data, size_t words) {
  const size_t at = out->size();
  out->resize(at + words);
  std::memcpy(out->data() + at, data, words * 4);
}

void Collect(const std::filesystem::path& folder, const std::filesystem::path& target, uint64_t id) {
  const auto start = std::chrono::steady_clock::now();
  Reader list(gowj_shader_list, gowj_shader_list_end);
  const bool known = list.Left() >= 64 && !std::memcmp(list.At(), "GPL1", 4);
  list.Skip(4 + 8 + 12);
  const uint32_t package_count = list.U32(), shader_count = list.U32(), patch_count = list.U32();
  const uint32_t pipeline_count = list.U32(), pipeline_size = list.U32();
  std::vector<std::filesystem::path> files;
  for (uint32_t i = 0; i < package_count && list.Left(); ++i) {
    const size_t n = *list.At();
    list.Skip(1);
    files.push_back(folder / std::string(reinterpret_cast<const char*>(list.At()), std::min(n, list.Left())));
    list.Skip(n);
  }
  if (!known || pipeline_size % 4 ||
      uint64_t(list.Left()) != uint64_t(shader_count) * 28 + uint64_t(patch_count) * 8 + uint64_t(pipeline_count) * pipeline_size) {
    REXLOG_WARN("PRELOAD: the shader list of this build cannot be read");
    return;
  }
  std::unordered_multimap<uint64_t, uint32_t> by_base;  // hash of the code in the game files -> shader
  std::vector<Shader> shaders(shader_count);
  uint32_t first = 0;
  for (uint32_t i = 0; i < shader_count; ++i) {
    Shader& s = shaders[i];
    s.hash = list.U64();
    by_base.emplace(list.U64(), i);
    s.type = list.U32();
    s.words = list.U32();
    s.patch_count = list.U32();
    s.patches = first;
    first += s.patch_count;
  }
  std::vector<std::pair<uint32_t, uint32_t>> patches(patch_count);  // word, value as the big-endian number
  for (auto& [word, value] : patches) {
    word = list.U32();
    value = list.U32();
  }
  if (first != patch_count) return;

  std::vector<uint32_t> out = {0x31505747, uint32_t(id), uint32_t(id >> 32), 0, pipeline_count, pipeline_size};
  std::unordered_set<uint32_t> missing;
  for (uint32_t i = 0; i < shader_count; ++i) missing.insert(i);
  size_t unreadable = 0;
  const auto take = [&](const uint8_t* code, size_t size, bool pixel) {
    if (missing.empty()) return;
    const auto [from, to] = by_base.equal_range(XXH3_64bits(code, size));
    for (auto it = from; it != to; ++it) {
      const Shader& shader = shaders[it->second];
      if (shader.words * 4 != size || shader.type != uint32_t(pixel) || !missing.count(it->second)) continue;
      Bytes ready(code, code + size);
      for (uint32_t i = 0; i < shader.patch_count; ++i) {
        const auto [word, value] = patches[shader.patches + i];
        if (word >= shader.words) continue;
        for (int k = 0; k < 4; ++k) ready[word * 4 + k] = uint8_t(value >> (24 - k * 8));
      }
      if (XXH3_64bits(ready.data(), ready.size()) != shader.hash) continue;
      const uint32_t head[4] = {uint32_t(shader.hash), uint32_t(shader.hash >> 32), shader.type, shader.words};
      Add(&out, head, 4);
      Add(&out, ready.data(), shader.words);
      ++out[3];
      missing.erase(it->second);
    }
  };
  const auto read = [&](const std::vector<std::filesystem::path>& paths) {
    for (size_t i = 0; i < paths.size() && !missing.empty(); ++i) {
      Bytes file;
      if (!ReadAll(paths[i], &file) || !ForEachShader(file, take)) ++unreadable;
    }
  };
  read(files);
  std::error_code ec;
  if (!missing.empty()) {
    // Another edition of the game may keep them elsewhere: look through all packages.
    std::vector<std::filesystem::path> rest;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
      if (it->path().extension() == ".xxx" && std::find(files.begin(), files.end(), it->path()) == files.end()) rest.push_back(it->path());
    read(rest);
  }
  Add(&out, list.At(), list.Left() / 4);

  // Under another name first: the renderer waits for this file.
  std::filesystem::path part = target;
  part += ".part";
  std::filesystem::create_directories(target.parent_path(), ec);
  std::FILE* f = std::fopen(part.c_str(), "wb");
  bool ok = f && std::fwrite(out.data(), 4, out.size(), f) == out.size();
  if (f) ok = std::fclose(f) == 0 && ok;
  if (ok) std::filesystem::rename(part, target, ec);
  REXLOG_WARN("PRELOAD: {} of {} shaders found in the game files, {} pipelines, {} packages unreadable, {} ms{}", out[3], shader_count, pipeline_count,
              unreadable, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count(),
              ok && !ec ? "" : ", NOT SAVED");
}

}  // namespace

void PreloadShaders(const std::filesystem::path& game_root, const std::filesystem::path& cache_root) {
  const char* off = std::getenv("GOWJ_PRELOAD");
  if (off && off[0] == '0') return;
  const uint64_t id = XXH3_64bits(gowj_shader_list, size_t(gowj_shader_list_end - gowj_shader_list));
  const std::filesystem::path target = cache_root / "shaders" / "prepare.bin";
  if (std::FILE* f = std::fopen(target.c_str(), "rb")) {
    uint32_t head[3] = {};
    const bool same = std::fread(head, 4, 3, f) == 3 && head[1] == uint32_t(id) && head[2] == uint32_t(id >> 32);
    std::fclose(f);
    if (same) return;
    std::error_code ec;
    std::filesystem::remove(target, ec);  // of an earlier version of this program
  }
  std::thread(Collect, game_root / "GearGame" / "CookedXbox360", target, id).detach();
}

}  // namespace rex::glue

#endif
