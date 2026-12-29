// gowj - performance overlay and in-game menu (see gowj_overlay.cpp).

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include <rex/ui/virtual_key.h>

struct ID3D12CommandQueue;
struct IDXGISwapChain3;
namespace rex::ui {
class Window;
class Presenter;
class ImmediateDrawer;
}  // namespace rex::ui

namespace rex::glue {

// kind 0 = Present, 1 = guest output refresh (the frames the game really rendered).
void OverlayNoteFrame(size_t kind, uint64_t interval_us);
// Draws into the current back buffer, which is in PRESENT state before and after.
void OverlayRender(IDXGISwapChain3* chain, ID3D12CommandQueue* queue);

// A line of text for a moment.
void OverlayNotice(const std::string& text);
void OverlaySetConfigPath(const std::filesystem::path& path);
bool OverlayMenuOpen();
// Window input. True when the overlay used the key, so the game must not see it.
bool OverlayKey(rex::ui::VirtualKey key, bool down);
void OverlayMouse(int x, int y);
void OverlayMouseButton(int button, bool down);  // 0 left, 1 right
void OverlayMouseWheel(float detents);

#ifndef _WIN32
// Drawn by the runtime: once the window can paint, and before it goes. On the window's thread.
void OverlayCreate(rex::ui::Window* window, rex::ui::Presenter* presenter, rex::ui::ImmediateDrawer* immediate);
void OverlayDestroy();
#endif

}  // namespace rex::glue
