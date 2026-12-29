// Low latency: NVIDIA Reflex, AMD Anti-Lag 2 or Intel XeLL, whichever the card has, and a plain limit of the
// frames in the pipeline everywhere else. See gowj_latency.cpp.
#pragma once

#include <cstdint>

struct ID3D12Device;

namespace rex::glue {

// Called by the game's look code, which runs once in every frame, on the thread that reads the input.
void LatencyNoteGameThread();
// Before the game reads the controller of player `user`. Waits here when a frame is still too young.
void LatencyBeforeInput(uint32_t user);
// The emulated graphics card finished a frame of the game.
void LatencyFrameDone();
// Around every present, on the presenting thread.
void LatencyPresent(ID3D12Device* device, bool start);
// True while the frame limit (gowj_pace_hz) is kept here.
bool LatencyPaces();
// The frame the game is working on, and the one the graphics thread finishes next.
uint64_t LatencyFrame();
uint64_t LatencyNextFinished();
// Seconds since the game read the input of a frame (one of the last 64).
double LatencySinceInput(uint64_t frame);
// "Reflex", "Anti-Lag 2", "XeLL", "On" or "" and the time from input to present in milliseconds.
const char* LatencyName();
double LatencyMs();

}  // namespace rex::glue
