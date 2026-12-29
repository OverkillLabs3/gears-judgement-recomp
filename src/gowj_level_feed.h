// gowj - gives the renderer what path tracing needs: which constants of the game's shaders hold light, and what stands in
// the level that is being played. Only read while path tracing is on.
#pragma once

namespace rex::glue {

// Once, before the game opens its files.
void StartLevelFeed();

}  // namespace rex::glue
