// Lists every shader in the game's packages, for tools/build_shader_list.py. Developer tool, writes game code: keep its output private.
//   shader_index <CookedXbox360 folder> <output>
// Output: u32 packages, {u8 length, name}, then for every distinct code {u64 hash, u32 pixel, u32 bytes, u32 count, u16 package[count], code}.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>
#include <atomic>
#include <unordered_map>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include "../src/gowj_packages.h"

int main(int argc, char** argv) {
  if (argc != 3) return std::cerr << "shader_index <CookedXbox360 folder> <output>\n", 2;
  std::vector<std::filesystem::path> files;
  for (const auto& e : std::filesystem::directory_iterator(argv[1]))
    if (e.path().extension() == ".xxx" || e.path().filename().string().starts_with("GlobalShaderCache")) files.push_back(e.path());
  std::sort(files.begin(), files.end());
  struct Entry {
    bool pixel;
    std::vector<uint16_t> packages;
    rex::glue::Bytes code;
  };
  std::map<uint64_t, Entry> all;
  size_t bad = 0;
  std::mutex lock;
  std::atomic<size_t> next{0};
  const auto work = [&] {
    for (size_t i; (i = next++) < files.size();) {
      std::ifstream in(files[i], std::ios::binary);
      const rex::glue::Bytes file((std::istreambuf_iterator<char>(in)), {});
      std::unordered_map<uint64_t, Entry> mine;
      const bool ok = rex::glue::ForEachShader(file, [&](const uint8_t* p, size_t n, bool pixel) { mine.try_emplace(XXH3_64bits(p, n), Entry{pixel, {}, {p, p + n}}); });
      std::lock_guard<std::mutex> guard(lock);
      if (!ok) ++bad, std::cerr << files[i].filename().string() << " unreadable\n";
      for (auto& [h, e] : mine) all.try_emplace(h, std::move(e)).first->second.packages.push_back(uint16_t(i));
    }
  };
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) threads.emplace_back(work);
  for (auto& t : threads) t.join();
  std::ofstream out(argv[2], std::ios::binary);
  const auto u32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
  u32(uint32_t(files.size()));
  for (const auto& f : files) {
    const std::string n = f.filename().string();
    out.put(char(n.size())) << n;
  }
  for (const auto& [h, e] : all) {
    out.write(reinterpret_cast<const char*>(&h), 8);
    u32(e.pixel);
    u32(uint32_t(e.code.size()));
    u32(uint32_t(e.packages.size()));
    out.write(reinterpret_cast<const char*>(e.packages.data()), std::streamsize(e.packages.size() * 2));
    out.write(reinterpret_cast<const char*>(e.code.data()), std::streamsize(e.code.size()));
  }
  std::cout << files.size() << " files, " << bad << " unreadable, " << all.size() << " different shaders\n";
}
