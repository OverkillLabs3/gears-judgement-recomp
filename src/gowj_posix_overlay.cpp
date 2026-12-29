// gowj - performance overlay (F12) and in-game menu (Insert) outside Windows.
//
// The runtime's own ImGui drawer paints them after the game's picture. It is a second one, apart from the one of the
// runtime's windows: a context, font and style of its own. What they show is in gowj_overlay_ui.h, shared with the
// Direct3D 12 build. The runtime passes keys and mouse to the drawer by itself while the menu is open.

#ifndef _WIN32

#include "gowj_overlay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/window.h>

#include <imgui.h>

#include "gowj_frame_stats.h"
#include "gowj_quality.h"

REXCVAR_DEFINE_BOOL(gowj_show_fps, false, "gfx",
                    "Show the performance overlay when the game starts. F12 changes it in the game.");

using rex::ui::VirtualKey;

namespace {

constexpr double kDefaultSensitivity = 0.003;

enum class Performance { kHidden, kCompact, kExpanded };

std::mutex g_mu;  // frames are noted on the graphics thread, everything else happens on the window's
FrameStats g_stats;
Performance g_performance = Performance::kHidden;
std::atomic<bool> g_menu{false};
std::string g_notice;
double g_notice_until = 0;
unsigned g_back_w = 0, g_back_h = 0;
std::filesystem::path g_config;
std::string g_saved_limit = "60";

double NowMs() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Notice(std::string text) {
  g_notice = std::move(text);
  g_notice_until = NowMs() + 2500;
}

uint32_t GowjPicturesShown() { return 0; }  // only frame generation shows more than the game makes

#include "gowj_overlay_ui.h"

// The shaders of the whole game are compiled beside the game at the first start. Percent, or -1 when there is nothing to
// say; waiting is true as long as that may still change.
int Preparing(bool* waiting) {
  static const double start = NowMs();
  static double next = 0;
  static int percent = -1, total = 0;
  if (NowMs() >= next && total >= 0) {
    next = NowMs() + 500;
    total = std::atoi(rex::cvar::GetFlagByName("vulkan_prepare_total").c_str());
    percent = total > 0 ? int(int64_t(std::atoi(rex::cvar::GetFlagByName("vulkan_prepare_done").c_str())) * 100 / total) : -1;
  }
  *waiting = total > 0 || (total == 0 && NowMs() < start + 60000);
  return percent;
}

bool Visible() {
  bool waiting;
  Preparing(&waiting);
  return waiting || g_menu || g_performance != Performance::kHidden || NowMs() < g_notice_until;
}

rex::ui::Window* g_window = nullptr;
std::unique_ptr<rex::ui::ImGuiDrawer> g_drawer;

// Exists only while there is something to see: a drawer with a dialog takes part in the window's input.
class Overlay final : public rex::ui::ImGuiDialog {
 public:
  static void Show() {
    if (!shown_ && g_drawer) shown_ = new Overlay(g_drawer.get());
  }
  static void Destroy() { delete shown_; }

 private:
  explicit Overlay(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}
  ~Overlay() override { shown_ = nullptr; }

  void OnDraw(ImGuiIO& io) override {
    std::lock_guard lock(g_mu);
    if (!Visible()) return Close();
    g_back_w = g_window->GetActualPhysicalWidth();
    g_back_h = g_window->GetActualPhysicalHeight();
    // The sizes are those of the Windows version: 27 pixels of text on 1080 lines.
    const float scale = 1.5f * std::clamp(io.DisplaySize.y / 1080, 0.67f, 2.0f);
    if (scale != scale_) {
      scale_ = scale;
      ApplyStyle(scale);
    }
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
    ImGui::PushFont(nullptr, 18 * scale);
    const bool notice = NowMs() < g_notice_until;
    float top = ImGui::GetFontSize() / 2;
    if (g_performance != Performance::kHidden) top = DrawPerformance();
    if (notice) top = DrawNotice(top);
    bool waiting;
    if (const int percent = Preparing(&waiting); percent >= 0) {
      char text[64];
      std::snprintf(text, sizeof text, "Preparing the graphics: %d%%", percent);
      const float size = ImGui::GetFontSize();
      ImGui::GetForegroundDrawList()->AddText(ImVec2(size + 1, io.DisplaySize.y - 2 * size + 1), IM_COL32(0, 0, 0, 200), text);
      ImGui::GetForegroundDrawList()->AddText(ImVec2(size, io.DisplaySize.y - 2 * size), IM_COL32(235, 235, 240, 220), text);
    }
    if (g_menu) DrawMenu(top);
    ImGui::PopFont();
  }

  float scale_ = 0;
  static inline Overlay* shown_ = nullptr;
};

}  // namespace

namespace rex::glue {

void OverlayNoteFrame(size_t kind, uint64_t interval_us) {
  if (kind != 1 || !interval_us) return;
  std::lock_guard lock(g_mu);
  g_stats.Add(NowMs(), interval_us / 1000.0);
}

void OverlaySetConfigPath(const std::filesystem::path& path) {
  std::lock_guard lock(g_mu);
  g_config = path;
}

bool OverlayMenuOpen() { return g_menu.load(std::memory_order_relaxed); }

bool OverlayKey(VirtualKey key, bool down) {
  const bool menu = OverlayMenuOpen();
  switch (key) {
    case VirtualKey::kInsert:
    case VirtualKey::kF12:
    case VirtualKey::kF9:  // the key of earlier versions
    case VirtualKey::kF8:
    case VirtualKey::kF5:
    case VirtualKey::kF6: break;
    case VirtualKey::kEscape:
      if (!menu) return false;
      break;
    default: return menu && down;  // the drawer has it; a release also goes to the game, which may have seen the press
  }
  if (!down) return true;
  std::lock_guard lock(g_mu);
  switch (key) {
    case VirtualKey::kInsert: g_menu = !menu; break;
    case VirtualKey::kEscape: g_menu = false; break;
    case VirtualKey::kF8: ToggleLimit(); break;
    case VirtualKey::kF5: StepSensitivity(-1); break;
    case VirtualKey::kF6: StepSensitivity(1); break;
    default:
      g_performance = g_performance == Performance::kHidden    ? Performance::kCompact
                      : g_performance == Performance::kCompact ? Performance::kExpanded
                                                               : Performance::kHidden;
  }
  Overlay::Show();
  return true;
}

void OverlayMouse(int, int) {}
void OverlayMouseButton(int, bool) {}
void OverlayMouseWheel(float) {}

void OverlayCreate(rex::ui::Window* window, rex::ui::Presenter* presenter, rex::ui::ImmediateDrawer* immediate) {
  if (!window || !presenter || !immediate) return;
  g_window = window;
  if (REXCVAR_GET(gowj_show_fps)) g_performance = Performance::kCompact;
  g_drawer = std::make_unique<rex::ui::ImGuiDrawer>(
      window, 128,
      [](ImFontAtlas* fonts) {
        // The launcher's typeface; without it the runtime's small font serves.
        const auto file = rex::filesystem::GetExecutablePath().parent_path() / "../share/launcher/fonts/Barlow-SemiBold.ttf";
        std::error_code ec;
        if (!std::filesystem::exists(file, ec)) return;
        fonts->Clear();
        if (!fonts->AddFontFromFileTTF(file.string().c_str(), 27)) fonts->AddFontDefault();
      });
  g_drawer->SetPresenterAndImmediateDrawer(presenter, immediate);
  if (Visible()) Overlay::Show();
}

void OverlayDestroy() {
  Overlay::Destroy();
  g_drawer.reset();
}

}  // namespace rex::glue

#endif
