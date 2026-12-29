// gowj - LZX decoder, see gowj_lzx.h. Written from the published description of the format.
//
// Two things differ from LZX in cabinet files: every piece has its length in front (big-endian, or 0xFF, unpacked size
// and packed size) and starts at a byte of its own, and a stored block of odd length has no filler byte behind it.

#include "gowj_lzx.h"

#include <algorithm>
#include <cstring>

namespace rex::glue {
namespace {

constexpr int kSlots = 34;  // of a 128 KB window
constexpr int kMain = 256 + kSlots * 8, kLengths = 249, kPiece = 0x8000;

// Canonical Huffman code: short codes from a table, longer ones by counting.
template <int kSymbols, int kFast>
struct Tree {
  uint8_t length[kSymbols] = {};
  uint16_t fast[1 << kFast];
  uint16_t sorted[kSymbols];
  uint32_t first[18], offset[18], count[18];

  bool Build() {
    std::memset(count, 0, sizeof count);
    for (uint8_t l : length) ++count[l];
    count[0] = 0;
    uint32_t code = 0, at = 0;
    for (int l = 1; l <= 16; ++l) {
      code <<= 1;
      first[l] = code;
      offset[l] = at;
      code += count[l];
      at += count[l];
      if (code > (1u << l)) return false;
    }
    uint32_t next[18];
    std::memcpy(next, offset, sizeof next);
    for (int s = 0; s < kSymbols; ++s)
      if (length[s]) sorted[next[length[s]]++] = uint16_t(s);
    std::memset(fast, 0xFF, sizeof fast);
    for (int l = 1; l <= kFast; ++l) {
      for (uint32_t i = 0; i < count[l]; ++i) {
        const uint32_t from = (first[l] + i) << (kFast - l);
        for (uint32_t k = 0; k < (1u << (kFast - l)); ++k) fast[from + k] = sorted[offset[l] + i];
      }
    }
    return true;
  }
};

class Decoder {
 public:
  Decoder(uint8_t* out, size_t size) : out_(out), size_(size) {}

  bool Piece(const uint8_t* in, size_t bytes, size_t plain) {
    in_ = in;
    end_ = in + bytes;
    bits_ = 0;
    held_ = 0;
    if (done_ + plain > size_) return false;
    if (!started_) {
      started_ = true;
      if (Bits(1)) return false;  // x86 call translation: never used on this machine
    }
    size_t left = plain;
    while (left) {
      if (!block_ && !Header()) return false;
      const size_t n = std::min<size_t>(left, block_);
      const size_t before = done_;
      if (type_ == 3) {
        if (size_t(end_ - in_) < n) return false;
        std::memcpy(out_ + done_, in_, n);
        in_ += n;
        done_ += n;
      } else if (!Run(n)) {
        return false;
      }
      const size_t made = done_ - before;
      if (made > left || made > block_) return false;  // a match never crosses the end of a piece or a block
      left -= made;
      block_ -= uint32_t(made);
    }
    return over_ <= 4;
  }

 private:
  void Need(int n) {
    while (held_ < n) {
      uint32_t w = 0;
      if (end_ - in_ >= 2) {
        w = in_[0] | uint32_t(in_[1]) << 8;
        in_ += 2;
      } else {
        ++over_;
      }
      bits_ |= uint64_t(w) << (48 - held_);
      held_ += 16;
    }
  }
  uint32_t Bits(int n) {
    if (!n) return 0;
    Need(n);
    const uint32_t v = uint32_t(bits_ >> (64 - n));
    bits_ <<= n;
    held_ -= n;
    return v;
  }
  template <int kSymbols, int kFast>
  int Symbol(const Tree<kSymbols, kFast>& t) {
    Need(16);
    const int quick = t.fast[bits_ >> (64 - kFast)];
    if (quick != 0xFFFF) {
      const int l = t.length[quick];
      bits_ <<= l;
      held_ -= l;
      return quick;
    }
    for (int l = kFast + 1; l <= 16; ++l) {
      const uint32_t code = uint32_t(bits_ >> (64 - l));
      if (code - t.first[l] < t.count[l]) {
        bits_ <<= l;
        held_ -= l;
        return t.sorted[t.offset[l] + code - t.first[l]];
      }
    }
    return -1;
  }
  bool Lengths(uint8_t* length, int from, int to) {
    Tree<20, 8> pre;
    for (uint8_t& l : pre.length) l = uint8_t(Bits(4));
    if (!pre.Build()) return false;
    for (int i = from; i < to;) {
      const int s = Symbol(pre);
      if (s < 0) return false;
      if (s < 17) {
        length[i] = uint8_t((length[i] + 17 - s) % 17);
        ++i;
        continue;
      }
      int run;
      uint8_t value = 0;
      if (s == 17) {
        run = 4 + int(Bits(4));
      } else if (s == 18) {
        run = 20 + int(Bits(5));
      } else {
        run = 4 + int(Bits(1));
        const int d = Symbol(pre);
        if (d < 0 || d > 16) return false;
        value = uint8_t((length[i] + 17 - d) % 17);
      }
      if (i + run > to) return false;
      std::memset(length + i, value, size_t(run));
      i += run;
    }
    return true;
  }
  bool Header() {
    type_ = int(Bits(3));
    block_ = Bits(16) << 8;
    block_ |= Bits(8);
    if (!block_) return false;
    if (type_ == 3) {
      if (!held_) Need(16);
      in_ -= size_t((held_ - 1) / 16) * 2;  // the filler is 1 to 16 bits; words read ahead of it go back
      held_ = 0;
      bits_ = 0;
      if (end_ - in_ < 12) return false;
      std::memcpy(recent_, in_, 12);
      in_ += 12;
      return true;
    }
    if (type_ != 1 && type_ != 2) return false;
    if (type_ == 2) {
      for (uint8_t& l : aligned_.length) l = uint8_t(Bits(3));
      if (!aligned_.Build()) return false;
    }
    return Lengths(main_.length, 0, 256) && Lengths(main_.length, 256, kMain) && main_.Build() && Lengths(length_.length, 0, kLengths) &&
           length_.Build();
  }
  bool Run(size_t n) {
    const size_t stop = done_ + n;
    while (done_ < stop) {
      const int s = Symbol(main_);
      if (s < 0) return false;
      if (s < 256) {
        out_[done_++] = uint8_t(s);
        continue;
      }
      size_t length = size_t(s & 7) + 2;
      if (length == 9) {
        const int more = Symbol(length_);
        if (more < 0) return false;
        length += size_t(more);
      }
      const int slot = (s - 256) >> 3;
      uint32_t distance;
      if (slot == 0) {
        distance = recent_[0];
      } else if (slot < 3) {
        distance = recent_[slot];
        recent_[slot] = recent_[0];
        recent_[0] = distance;
      } else {
        const int extra = slot < 4 ? 0 : slot / 2 - 1;
        const uint32_t base = slot < 4 ? uint32_t(slot) : (2u + (slot & 1)) << extra;
        if (type_ == 2 && extra >= 3) {
          distance = base + (Bits(extra - 3) << 3);
          const int low = Symbol(aligned_);
          if (low < 0) return false;
          distance += uint32_t(low);
        } else {
          distance = base + Bits(extra);
        }
        distance -= 2;
        recent_[2] = recent_[1];
        recent_[1] = recent_[0];
        recent_[0] = distance;
      }
      if (!distance || distance > done_ || done_ + length > size_) return false;
      const uint8_t* from = out_ + done_ - distance;
      for (size_t i = 0; i < length; ++i) out_[done_ + i] = from[i];
      done_ += length;
    }
    return true;
  }

  uint8_t* out_;
  size_t size_, done_ = 0;
  const uint8_t *in_ = nullptr, *end_ = nullptr;
  uint64_t bits_ = 0;
  int held_ = 0, over_ = 0, type_ = 0;
  uint32_t block_ = 0;
  uint32_t recent_[3] = {1, 1, 1};
  bool started_ = false;
  Tree<kMain, 11> main_;
  Tree<kLengths, 9> length_;
  Tree<8, 7> aligned_;
};

}  // namespace

bool LzxUnpack(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
  Decoder d(out, out_size);
  size_t at = 0, made = 0;
  while (made < out_size && at + 2 <= in_size) {
    size_t plain = kPiece, packed;
    if (in[at] == 0xFF) {
      if (at + 5 > in_size) return false;
      plain = size_t(in[at + 1]) << 8 | in[at + 2];
      packed = size_t(in[at + 3]) << 8 | in[at + 4];
      at += 5;
    } else {
      packed = size_t(in[at]) << 8 | in[at + 1];
      at += 2;
    }
    if (!packed || !plain || at + packed > in_size) return false;
    plain = std::min(plain, out_size - made);
    if (!d.Piece(in + at, packed, plain)) return false;
    at += packed;
    made += plain;
  }
  return made == out_size;
}

}  // namespace rex::glue
