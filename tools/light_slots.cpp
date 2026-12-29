// Lists where the shaders that draw surfaces take the light of the level from, for tools/build_light_slots.py. Developer tool.
//   light_slots <CookedXbox360 folder> <output>
// Output, a line for each: hash of the code, P or V, name of its class, its first and its last parameters as hex.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include "../gpu/files/include/rex/graphics/d3d12/gowj_ucode.h"
#include "../src/gowj_lzx.cpp"
#include "../src/gowj_packages.cpp"

using namespace rex::glue;

namespace {

struct Reader {
  const Bytes& b;
  size_t at = 0;
  uint32_t U32() {
    const uint32_t v = at + 4 <= b.size() ? Big32(&b[at]) : 0;
    at += 4;
    return v;
  }
  std::string Text() {
    const int32_t n = int32_t(U32());
    std::string s;
    if (n > 0 && at + size_t(n) <= b.size()) s.assign(reinterpret_cast<const char*>(&b[at]), size_t(n) - 1);
    at += n >= 0 ? size_t(n) : size_t(-int64_t(n)) * 2;
    return s;
  }
};

std::string Hex(const Bytes& b, size_t from, size_t to) {
  static const char kDigits[] = "0123456789abcdef";
  std::string s;
  for (size_t i = from; i < to; ++i) (s += kDigits[b[i] >> 4]) += kDigits[b[i] & 15];
  return s;
}

struct Code {
  uint64_t hash;
  bool pixel;
};

// The game's own hash of a pixel shader. Vertex shaders are changed when they are loaded, so theirs leaves that out.
uint64_t Hash(const uint8_t* code, size_t size, bool pixel) {
  if (pixel) return XXH3_64bits(code, size);
  std::vector<uint32_t> words(size / 4);
  for (size_t i = 0; i < words.size(); ++i) words[i] = Big32(code + i * 4);
  rex::graphics::d3d12::gowj::ClearLinked(words);
  return XXH3_64bits(words.data(), words.size() * 4);
}

// The compressed code of a shader cache, by the id of the shader.
std::map<std::string, Code> ReadCodes(Reader& r) {
  std::map<std::string, Code> codes;
  const uint32_t kinds = r.U32();
  for (uint32_t k = 0; k < kinds; ++k) {
    r.at += 8;
    const uint32_t count = r.U32();
    const size_t entries = r.at;
    r.at += size_t(count) * 24;
    std::vector<Bytes> blocks(r.U32());
    for (Bytes& block : blocks) {
      const uint32_t size = r.U32(), packed = r.U32();
      block.resize(size);
      if (!LzxUnpack(&r.b[r.at], packed, block.data(), size)) block.clear();
      r.at += packed;
    }
    for (uint32_t i = 0; i < count; ++i) {
      const uint8_t* e = &r.b[entries + size_t(i) * 24];
      const uint32_t block = Big16(e + 16), from = Big16(e + 20), bytes = Big16(e + 22);
      const uint8_t* code;
      size_t size;
      if (block >= blocks.size() || from + bytes > blocks[block].size() || !rex::glue::Code(blocks[block].data() + from, bytes, &code, &size)) continue;
      const bool pixel = blocks[block][from + 3] == 0;
      codes[std::string(reinterpret_cast<const char*>(e), 16)] = {Hash(code, size, pixel), pixel};
    }
  }
  return codes;
}

// The shaders themselves come after their code: a class, an id, and the constants and textures of their parameters.
void ReadShaders(Reader& r, size_t end, const std::vector<std::string>& names, const std::map<std::string, Code>& codes, std::set<std::string>* lines) {
  const uint32_t count = r.U32();
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t name = r.U32();
    r.U32();
    const std::string id(reinterpret_cast<const char*>(&r.b[r.at]), 16);
    r.at += 36;
    const size_t next = r.U32(), from = r.at;
    if (next < from || next > end) return;
    r.at = next;
    const auto code = codes.find(id);
    if (code == codes.end() || name >= names.size()) continue;
    const std::string& kind = names[name];
    if (kind.find("TBasePass") == kind.npos && kind.find("TLight") == kind.npos) continue;
    const size_t first = from + (code->second.pixel ? 98 : 62);
    if (first + 24 > next) continue;
    char hash[20];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(code->second.hash));
    lines->insert(std::string(hash) + (code->second.pixel ? " P " : " V ") + kind + " " + Hex(r.b, first, std::min(first + 132, next)) + " " + Hex(r.b, next - 24, next));
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) return std::cerr << "light_slots <CookedXbox360 folder> <output>\n", 2;
  std::set<std::string> lines;
  for (const auto& e : std::filesystem::directory_iterator(argv[1])) {
    if (e.path().extension() != ".xxx") continue;
    std::ifstream in(e.path(), std::ios::binary);
    const Bytes file((std::istreambuf_iterator<char>(in)), {});
    Bytes b;
    if (!Unpack(file, &b)) continue;
    Reader r{b};
    r.at = 12;
    r.Text();
    r.U32();
    const uint32_t name_count = r.U32(), names_at = r.U32(), object_count = r.U32(), objects_at = r.U32();
    r.U32();
    const uint32_t imports_at = r.U32();
    std::vector<std::string> names(name_count);
    r.at = names_at;
    for (std::string& n : names) {
      n = r.Text();
      r.at += 8;
    }
    r.at = objects_at;
    for (uint32_t i = 0; i < object_count; ++i) {
      const int32_t type = int32_t(r.U32());
      r.at += 28;
      const size_t size = r.U32(), at = r.U32();
      r.U32();
      const uint32_t more = r.U32();
      const size_t next = r.at += size_t(more) * 4 + 20;
      if (type >= 0) continue;
      r.at = imports_at + size_t(-int64_t(type) - 1) * 28 + 20;
      const uint32_t name = r.U32();
      if (name < names.size() && names[name] == "ShaderCache") {
        r.at = at + 17;
        const auto codes = ReadCodes(r);
        ReadShaders(r, at + size, names, codes, &lines);
      }
      r.at = next;
    }
  }
  std::ofstream out(argv[2]);
  for (const std::string& l : lines) out << l << "\n";
  std::cout << lines.size() << " lines\n";
}
