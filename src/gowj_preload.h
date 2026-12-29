// gowj - every shader the game is known to need, taken from the player's own game files before the first start.
#pragma once

#include <filesystem>

namespace rex::glue {

// Fills the runtime's shader store (cache/shaders/shareable) once for every version of the list. The runtime then
// compiles what is new in it before the game starts. Returns at once when there is nothing to do.
void PreloadShaders(const std::filesystem::path& game_root, const std::filesystem::path& cache_root);

}  // namespace rex::glue
