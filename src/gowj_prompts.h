// The buttons painted into the game's icons follow the device in use. See gowj_prompts.cpp.
#pragma once

#include <cstdint>

namespace rex::glue {

// Starts once, when the game has its first player. keys come from GOWJ_PROMPT_KEYS (names in the order of ButtonId).
void StartButtonPrompts(uint8_t* membase);
// Whether the controller used last is a PlayStation one.
bool PadIsPlayStation();

}  // namespace rex::glue
