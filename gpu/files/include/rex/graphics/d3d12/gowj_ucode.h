#pragma once
// Knows a vertex shader again after the console's graphics library has linked it: that writes the layout of the corners into
// its fetches, and blanks what it hands to a pixel shader that does not read it.
// Also used by tools/light_slots.cpp, so it needs nothing of the engine.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace rex::graphics::d3d12::gowj {

// Clears every fetch and every export in the code, which is given in the byte order of this machine.
inline void ClearLinked(std::vector<uint32_t>& code) {
  const size_t slots = code.size() / 3;
  size_t flow = slots;  // the control flow comes first, up to the first instruction it runs
  for (size_t i = 0; i < flow; ++i) {
    const uint32_t a = code[i * 3], b = code[i * 3 + 1], c = code[i * 3 + 2];
    const uint64_t pair[2] = {a | uint64_t(b & 0xFFFF) << 32, b >> 16 | uint64_t(c) << 16};
    for (const uint64_t run : pair) {
      const uint32_t kind = run >> 44 & 15;
      if (!((kind >= 1 && kind <= 6) || kind == 13 || kind == 14)) continue;
      const size_t first = run & 0xFFF, count = run >> 12 & 7;
      if (!count) continue;
      flow = std::min(flow, first);
      for (size_t k = 0; k < count && first + k < slots; ++k)
        if (uint32_t* at = &code[(first + k) * 3]; run >> (16 + k * 2) & 1 || at[0] & 0x8000 || at[0] == 0xC8000000) std::fill_n(at, 3, 0u);
    }
  }
}

}  // namespace rex::graphics::d3d12::gowj
