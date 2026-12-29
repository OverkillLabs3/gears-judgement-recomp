// Low latency: NVIDIA Reflex, AMD Anti-Lag 2 or Intel XeLL, whichever the card has, and a plain limit of the
// frames in the pipeline everywhere else. See gowj_latency.cpp.
#pragma once

#include <cstdint>

struct ID3D12CommandQueue;
struct ID3D12Device;

namespace rex::glue {

// At the start of every frame of the game, on its own thread. Waits here when the frame is still too young, and returns the
// moment the frame stands for in microseconds (performance counter), 0 when there is nothing to go by.
uint64_t LatencyBeginFrame();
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
// The camera shows that the frame counted as `counted` is really `frame`.
void LatencyTrueFrame(uint64_t counted, uint64_t frame);
// Frame generation, for the driver's limiter: its three queues once; the number LatencyPresent gave the frame just handed
// over; around every present of the showing thread; and when the game's own part of a frame is with the card.
void LatencyFrameGenQueues(ID3D12CommandQueue* making, ID3D12CommandQueue* turning, ID3D12CommandQueue* showing);
uint64_t LatencyShownFrame();
void LatencyFrameGenPresent(ID3D12CommandQueue* queue, uint64_t frame, bool made_up, bool start);
void LatencyFrameGenHandedOver();
// The moment frame `frame` (one of the last 64) stands for, in microseconds.
uint64_t LatencyFrameUs(uint64_t frame);
// "Reflex", "Anti-Lag 2", "XeLL", "On" or "" and the time from input to present in milliseconds.
const char* LatencyName();
double LatencyMs();

}  // namespace rex::glue
