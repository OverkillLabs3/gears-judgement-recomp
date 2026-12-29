// gowj - LZX as the Xbox 360's XMemCompress writes it (128 KB window, pieces of 32 KB).
#pragma once

#include <cstddef>
#include <cstdint>

namespace rex::glue {

// Fills exactly out_size bytes; false when the data is damaged.
bool LzxUnpack(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size);

}  // namespace rex::glue
