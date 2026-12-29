// gowj - persistent D3D12 pipeline library (see gowj_pso_library.cpp).

#pragma once

#include <cstdint>

namespace rex::glue {

void InstallPsoLibrary();

// Before the runtime reads its shader store: when every pipeline is stored from an earlier start, the game does not wait
// for them.
void StartWithStoredPipelines();

// The small window that is shown while the game cannot draw yet.
enum class ProgressStep { kNone, kReading, kCompiling };
void SetProgress(ProgressStep step, uint32_t done, uint32_t total);

}  // namespace rex::glue
