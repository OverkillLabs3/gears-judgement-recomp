// gowj - see gowj_packages.h.

#include "gowj_packages.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_set>

#include "gowj_lzx.h"

namespace rex::glue {
namespace {

uint32_t Big32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint32_t Big16(const uint8_t* p) { return uint32_t(p[0]) << 8 | p[1]; }

// Runs task(0 .. count - 1) on all processor cores.
template <typename F>
void Parallel(size_t count, const F& task) {
  std::atomic<size_t> next{0};
  const auto work = [&] {
    for (size_t i; (i = next.fetch_add(1)) < count;) task(i);
  };
  std::vector<std::thread> threads;
  for (size_t i = 1; i < std::min<size_t>(count, std::max(1u, std::thread::hardware_concurrency())); ++i) threads.emplace_back(work);
  work();
  for (std::thread& t : threads) t.join();
}

// The whole package as it was before it was compressed. Every part of it starts with the package tag and a block size.
bool Unpack(const Bytes& file, Bytes* plain) {
  constexpr uint32_t kTag = 0x9E2A83C1, kBlock = 0x20000;
  struct Block {
    size_t from, size, to, plain;
  };
  std::vector<Block> blocks;
  size_t total = 0;
  if (file.size() < 64 || Big32(file.data()) != kTag) return false;
  size_t at = 0;
  if (Big32(&file[4]) != kBlock) {
    // The summary and the tables up to the first part are plain. That part begins where the names do.
    size_t p = 12;
    const int32_t folder = int32_t(Big32(&file[p]));
    if (folder < 0 || folder > 256) return false;
    p += 4 + size_t(folder) + 8;
    if (p + 4 > file.size()) return false;
    const uint32_t names = Big32(&file[p]);
    if (names > file.size()) return false;
    plain->assign(file.begin(), file.begin() + names);
    total = names;
    at = 16;
  }
  while (at + 16 <= file.size()) {
    if (Big32(&file[at]) != kTag || Big32(&file[at + 4]) != kBlock) {
      if (!blocks.empty() && blocks.back().from + blocks.back().size <= at) {
        // Parts follow each other, at most with a little padding.
        const size_t gap = at - (blocks.back().from + blocks.back().size);
        if (gap > 4096) break;
      }
      ++at;
      continue;
    }
    const size_t packed = Big32(&file[at + 8]), size = Big32(&file[at + 12]), count = (size + kBlock - 1) / kBlock;
    size_t table = at + 16, from = table + count * 8, to = total;
    if (from + packed > file.size() || size > (size_t(1) << 30)) {
      ++at;
      continue;
    }
    for (size_t i = 0; i < count; ++i, table += 8) {
      const Block b{from, Big32(&file[table]), to, Big32(&file[table + 4])};
      if (b.from + b.size > file.size() || b.to + b.plain > total + size) return false;
      blocks.push_back(b);
      from += b.size;
      to += b.plain;
    }
    total += size;
    at = from;
  }
  if (blocks.empty()) return false;
  plain->resize(total);
  std::atomic<bool> ok{true};
  Parallel(blocks.size(), [&](size_t i) {
    const Block& b = blocks[i];
    if (!LzxUnpack(&file[b.from], b.size, plain->data() + b.to, b.plain)) ok = false;
  });
  return ok;
}

// Calls code(data, bytes) for every compiled shader in the shader caches of an unpacked package.
template <typename F>
bool ForEachContainer(const Bytes& b, const F& code) {
  size_t p = 0;
  bool good = true;
  const auto u32 = [&] {
    const uint32_t v = p + 4 <= b.size() ? Big32(&b[p]) : (good = false, 0);
    p += 4;
    return v;
  };
  const auto text = [&] {
    const int32_t n = int32_t(u32());
    std::string s;
    if (n > 0 && p + size_t(n) <= b.size()) s.assign(reinterpret_cast<const char*>(&b[p]), size_t(n) - 1);
    p += n >= 0 ? size_t(n) : size_t(-int64_t(n)) * 2;
    return s;
  };
  u32();
  u32();
  u32();
  text();
  u32();
  const uint32_t name_count = u32(), names_at = u32(), export_count = u32(), exports_at = u32(), import_count = u32(), imports_at = u32();
  if (!good || name_count > (1u << 20) || export_count > (1u << 22) || import_count > (1u << 20)) return false;
  uint32_t cache_name = UINT32_MAX;
  p = names_at;
  for (uint32_t i = 0; i < name_count && good; ++i) {
    if (text() == "ShaderCache") cache_name = i;
    p += 8;
  }
  if (cache_name == UINT32_MAX) return good;
  std::unordered_set<int32_t> cache_classes;
  for (uint32_t i = 0; i < import_count && good; ++i) {
    p = size_t(imports_at) + size_t(i) * 28 + 20;
    if (u32() == cache_name) cache_classes.insert(-int32_t(i) - 1);
  }
  p = exports_at;
  for (uint32_t i = 0; i < export_count && good; ++i) {
    const int32_t type = int32_t(u32());
    p += 28;
    const size_t size = u32(), at = u32();
    u32();
    p += size_t(u32()) * 4 + 20;
    if (!cache_classes.count(type)) continue;
    const size_t next = p, end = at + size;
    if (end > b.size()) return false;
    p = at + 17;
    const uint32_t kinds = u32();
    for (uint32_t k = 0; k < kinds && good && p < end; ++k) {
      p += 8;
      const uint32_t count = u32();
      const size_t entries = p;
      p += size_t(count) * 24;
      const uint32_t packed_count = u32();
      if (!good || p > end || packed_count > 65536) return false;
      std::vector<Bytes> packed(packed_count);
      for (Bytes& x : packed) {
        const uint32_t plain_size = u32(), packed_size = u32();
        if (!good || p + packed_size > end || plain_size > (1u << 24)) return false;
        x.resize(plain_size);
        if (!LzxUnpack(&b[p], packed_size, x.data(), plain_size)) x.clear();
        p += packed_size;
      }
      for (uint32_t j = 0; j < count; ++j) {
        const uint8_t* e = &b[entries + size_t(j) * 24 + 16];
        const uint32_t block = Big16(e), from = Big16(e + 4), bytes = Big16(e + 6);
        if (block < packed_count && size_t(from) + bytes <= packed[block].size()) code(packed[block].data() + from, bytes);
      }
    }
    p = next;
  }
  return good;
}

// The part of a compiled shader that the graphics chip runs.
bool Code(const uint8_t* s, size_t bytes, const uint8_t** out, size_t* size) {
  if (bytes < 36 || s[0] != 0x10 || s[1] != 0x2A || s[2] != 0x11 || s[3] > 1) return false;
  const size_t header = Big32(s + 4), data = Big32(s + 8), info = Big32(s + 24);
  if (header + data > bytes || info + 8 > header) return false;
  const size_t at = Big32(s + info), n = Big32(s + info + 4);
  if (!n || n % 4 || at + n > data) return false;
  *out = s + header + at;
  *size = n;
  return true;
}

}  // namespace

bool UnpackPackage(const Bytes& file, Bytes* plain) { return Unpack(file, plain); }

bool ForEachShader(const Bytes& file, const std::function<void(const uint8_t*, size_t, bool pixel)>& code) {
  const auto container = [&](const uint8_t* s, size_t bytes) {
    const uint8_t* at;
    size_t size;
    if (Code(s, bytes, &at, &size)) code(at, size, s[3] == 0);
  };
  if (file.size() > 4 && !std::memcmp(file.data(), "GSMB", 4)) {  // the engine's own shaders, not compressed
    for (size_t p = 0; p + 36 < file.size(); ++p)
      if (file[p] == 0x10 && file[p + 1] == 0x2A && file[p + 2] == 0x11) container(&file[p], file.size() - p);
    return true;
  }
  Bytes plain;
  return Unpack(file, &plain) && ForEachContainer(plain, container);
}

}  // namespace rex::glue
