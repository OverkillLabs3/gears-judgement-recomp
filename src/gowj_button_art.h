// The buttons that are painted into the game's icons, drawn anew: as the player's keys or as PlayStation buttons.
// Everything is drawn here; no picture of the game is part of the program.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rex::glue {

enum class ButtonStyle { kXbox, kKeyboard, kPlayStation };  // kXbox: as the game has them

enum ButtonId { kButtonA, kButtonB, kButtonX, kButtonY, kButtonLB, kButtonRB, kButtonLT, kButtonRT, kButtonRS, kButtonUp, kButtonDown, kButtonLeft, kButtonRight, kButtonCount };

// A texture of the game with buttons in it, as it lies in the console's memory (tiled, compressed, big-endian).
struct IconTexture {
  const char* name;
  int size;            // width and height in pixels
  size_t bytes;
  uint64_t hash;       // XXH3-64 of all bytes
  uint32_t mark_at;    // where the mark stands, always within the first 4096 bytes
  uint8_t mark[16];
};
extern const IconTexture kIconTextures[];
extern const size_t kIconTextureCount;

// Redraws the buttons of kIconTextures[index] in `data`, the original's bytes. keys: the name of the key for every ButtonId,
// "LMB", "RMB", "MMB" and "WHEEL" become a mouse.
void DrawButtons(size_t index, ButtonStyle style, const std::string keys[kButtonCount], std::vector<uint8_t>* data);

}  // namespace rex::glue
