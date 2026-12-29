// gowj - reads the shaders out of the game's packages (Unreal Engine 3, version 846, Xbox 360).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace rex::glue {

using Bytes = std::vector<uint8_t>;

// Calls code(code, bytes) with the machine code of every shader in the file: a package or the engine's own shader file.
// Code may come more than once. False when the file is damaged or of another kind; what was readable has been reported.
bool ForEachShader(const Bytes& file, const std::function<void(const uint8_t*, size_t, bool pixel)>& code);

}  // namespace rex::glue
