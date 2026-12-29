// gowj - ReXGlue Recompiled Project
//
// Performance overlay (F12) and in-game menu (Insert).
//
// Drawn with ImGui into the back buffer after the final-image pipeline (gowj_fsr.cpp), right before
// Present. So SMAA and FSR stay on behind the menu and a change shows at once. The library is compiled
// into the game: the runtime has a copy of its own, with one current context for all threads, which this
// must not touch.
//
// The menu holds the settings that work without a restart. It writes them to config/gowj.toml, where the
// launcher finds them.

#include "gowj_overlay.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

#include "../third_party/imgui/imgui.h"
#include "../third_party/imgui/imgui_impl_dx12.h"
#include "gowj_frame_stats.h"
#include "gowj_quality.h"

REXCVAR_DEFINE_BOOL(gowj_show_fps, false, "gfx",
                    "Show the performance overlay when the game starts. F12 changes it in the game.");

using Microsoft::WRL::ComPtr;
using rex::ui::VirtualKey;

extern "C" uint32_t GowjPicturesShown();  // gowj_fsr.cpp

namespace {

constexpr UINT kFrames = 3;
constexpr UINT kDescriptors = 32;
constexpr double kDefaultSensitivity = 0.003;

enum class Performance { kHidden, kCompact, kExpanded };

struct Renderer {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12DescriptorHeap> srv, rtv;
  UINT srv_size = 0;
  bool srv_used[kDescriptors] = {};
  ComPtr<ID3D12CommandAllocator> alloc[kFrames];
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  HANDLE event = nullptr;
  UINT64 value = 0, frame_value[kFrames] = {};
  UINT frame = 0, height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  bool ready = false, failed = false;
};

std::mutex g_mu;  // everything below; input comes from the window thread, drawing from the present thread
Renderer r;
FrameStats g_stats;
Performance g_performance = Performance::kHidden;
bool g_performance_set = false;
std::atomic<bool> g_menu{false};
std::string g_notice;
double g_notice_until = 0;
UINT g_client_w = 0, g_client_h = 0, g_back_w = 0, g_back_h = 0;
std::filesystem::path g_config;
std::string g_saved_limit = "60";

double NowMs() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Notice(std::string text) {
  g_notice = std::move(text);
  g_notice_until = NowMs() + 2500;
}

// Replaces the value of a top-level key in gowj.toml, or adds the key. The rest of the file stays as it is.
void SaveSetting(std::string_view key, const std::string& value) {
  if (g_config.empty()) return;
  std::string text;
  {
    std::ifstream in(g_config, std::ios::binary);
    if (!in) return;
    text.assign(std::istreambuf_iterator<char>(in), {});
  }
  const std::string eol = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  size_t line = 0, table = text.size();
  bool found = false;
  while (line < text.size()) {
    size_t end = text.find('\n', line);
    if (end == std::string::npos) end = text.size();
    size_t at = text.find_first_not_of(" \t", line);
    if (at < end && text[at] == '[') {
      table = line;
      break;
    }
    if (at < end && text.compare(at, key.size(), key) == 0) {
      size_t eq = text.find_first_not_of(" \t", at + key.size());
      if (eq < end && text[eq] == '=') {
        size_t from = eq + 1, to = std::min(text.find('#', from), end);
        while (to > from && (text[to - 1] == ' ' || text[to - 1] == '\t' || text[to - 1] == '\r')) --to;
        text.replace(from, to - from, " " + value);
        found = true;
        break;
      }
    }
    line = end + 1;
  }
  if (!found) {
    std::string add = std::string(key) + " = " + value + eol;
    if (table == text.size() && !text.empty() && text.back() != '\n') add = eol + add;
    text.insert(table, add);
  }
  std::filesystem::path temp = g_config;
  temp += ".new";
  {
    std::ofstream out(temp, std::ios::binary);
    out << text;
    out.flush();
    if (!out) return;
  }
  if (!MoveFileExW(temp.c_str(), g_config.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    REXLOG_WARN("menu: gowj.toml not saved ({})", GetLastError());
    DeleteFileW(temp.c_str());
  }
}

std::string Get(std::string_view name) { return rex::cvar::GetFlagByName(name); }

void Set(std::string_view name, const std::string& value, bool save = true) {
  if (rex::cvar::SetFlagByName(name, value) && save) SaveSetting(name, value);
}

// ---- look: the launcher's near black, light text and one red accent ----

const ImVec4 kAccent(0.93f, 0.17f, 0.22f, 1.00f);

void ApplyStyle(float scale) {
  ImGuiStyle& s = ImGui::GetStyle();
  s = ImGuiStyle();
  s.WindowPadding = ImVec2(10, 6);
  s.FramePadding = ImVec2(6, 2);
  s.ItemSpacing = ImVec2(6, 3);
  s.WindowRounding = s.FrameRounding = 0;
  s.WindowBorderSize = 1;
  s.FrameBorderSize = 0;
  ImVec4* c = s.Colors;
  c[ImGuiCol_Text] = ImVec4(0.95f, 0.95f, 0.96f, 1);
  c[ImGuiCol_TextDisabled] = ImVec4(0.55f, 0.58f, 0.63f, 1);
  c[ImGuiCol_WindowBg] = ImVec4(0.067f, 0.067f, 0.078f, 0.92f);
  c[ImGuiCol_Border] = ImVec4(0.22f, 0.22f, 0.25f, 1);
  c[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.14f, 0.16f, 1);
  c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = ImVec4(0.067f, 0.067f, 0.067f, 1);
  c[ImGuiCol_Button] = ImVec4(0.14f, 0.14f, 0.16f, 1);
  c[ImGuiCol_ButtonHovered] = c[ImGuiCol_HeaderHovered] = ImVec4(0.20f, 0.20f, 0.23f, 1);
  c[ImGuiCol_ButtonActive] = kAccent;
  c[ImGuiCol_HeaderActive] = ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.8f);
  c[ImGuiCol_Separator] = ImVec4(0.19f, 0.19f, 0.20f, 1);
  c[ImGuiCol_NavCursor] = c[ImGuiCol_Text];
  c[ImGuiCol_PlotLines] = kAccent;
  s.ScaleAllSizes(scale);
}

ImU32 Col(ImGuiCol color, float alpha = 1) { return ImGui::GetColorU32(color, alpha); }

void Heading(const char* text, bool first = false) {
  if (!first) ImGui::Separator();
  ImGui::TextColored(kAccent, "%s", text);
}

// One row: the label, and the value in a box with an arrow at each end where there is more. Returns the
// step asked for: the arrows and the Left and Right keys step and stop at the ends, a click elsewhere or
// Enter steps on and starts over.
int Row(const char* label, const char* value, bool lit, bool can_down, bool can_up, bool arrows) {
  const ImGuiStyle& s = ImGui::GetStyle();
  const float em = ImGui::GetFontSize(), frame = ImGui::GetFrameHeight();
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(s.ItemSpacing.x, 0));
  const bool pressed = ImGui::InvisibleButton(label, ImVec2(ImGui::GetContentRegionAvail().x, frame + s.ItemSpacing.y),
                                              ImGuiButtonFlags_EnableNav);
  ImGui::PopStyleVar();
  const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
  const float middle = (min.y + max.y) / 2;
  const ImVec2 box_min(max.x - em * 7.2f, middle - frame / 2), box_max(max.x, middle + frame / 2);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  if (ImGui::IsItemHovered()) draw->AddRectFilled(min, max, Col(ImGui::IsItemActive() ? ImGuiCol_HeaderActive : ImGuiCol_HeaderHovered));
  draw->AddText(ImVec2(min.x + s.FramePadding.x, middle - em / 2), Col(ImGuiCol_Text), label);
  draw->AddRectFilled(box_min, box_max, lit ? ImGui::GetColorU32(kAccent) : Col(ImGuiCol_FrameBg));
  const auto text = [&](float center, const char* t, ImU32 color) {
    const ImVec2 size = ImGui::CalcTextSize(t);
    draw->AddText(ImVec2(center - size.x / 2, middle - size.y / 2), color, t);
  };
  text((box_min.x + box_max.x) / 2, value, Col(lit ? ImGuiCol_WindowBg : ImGuiCol_TextDisabled));
  if (arrows) {
    const ImGuiCol color = lit ? ImGuiCol_WindowBg : ImGuiCol_Text;
    text(box_min.x + frame / 2, "<", Col(color, can_down ? 1.0f : 0.35f));
    text(box_max.x - frame / 2, ">", Col(color, can_up ? 1.0f : 0.35f));
    if (ImGui::IsItemFocused()) {
      if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) return can_down ? -1 : 0;
      if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) return can_up ? 1 : 0;
    }
    if (pressed && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
      const float x = ImGui::GetIO().MouseClickedPos[0].x;
      if (x >= box_min.x && x < box_min.x + frame) return can_down ? -1 : 0;
      if (x >= box_max.x - frame) return can_up ? 1 : 0;
    }
  }
  return pressed ? 2 : 0;
}

void Toggle(const char* label, const char* name) {
  const bool on = Get(name) == "true";
  if (Row(label, on ? "ON" : "OFF", on, false, false, false)) Set(name, on ? "false" : "true");
}

struct Option {
  const char* text;
  double value;
};

// Returns the index of a new choice, or -1. A value from the file that is not in the list picks the nearest.
int Choice(const char* label, const Option* options, int count, double current, int plain) {
  int index = 0;
  for (int i = 1; i < count; ++i) {
    if (std::abs(options[i].value - current) < std::abs(options[index].value - current)) index = i;
  }
  const int step = Row(label, options[index].text, index != plain, index > 0, index < count - 1, true);
  if (step == 0) return -1;
  return step == 2 ? (index + 1) % count : index + step;
}

struct Name {
  const char* text;
  const char* value;
};

void ChoiceOf(const char* label, const char* name, const Name* names, int count, int plain) {
  const std::string current = Get(name);
  int index = plain;
  for (int i = 0; i < count; ++i) {
    if (current == names[i].value) index = i;
  }
  const int step = Row(label, names[index].text, index != plain, index > 0, index < count - 1, true);
  if (!step) return;
  const std::string value = names[step == 2 ? (index + 1) % count : index + step].value;
  // Text needs its quotes in the file: without them the whole file is refused at the next start.
  if (rex::cvar::SetFlagByName(name, value)) SaveSetting(name, '"' + value + '"');
}

std::string LimitText(const std::string& hz) { return hz.empty() || hz == "0" ? "unlocked" : hz + " FPS"; }

void SetSensitivity(double percent) {
  char value[32];
  std::snprintf(value, sizeof(value), "%.6g", kDefaultSensitivity * percent / 100);
  Set("mnk_raw_look_scale", value);
}

double Sensitivity() { return std::atof(Get("mnk_raw_look_scale").c_str()) / kDefaultSensitivity * 100; }

void StepSensitivity(int step) {
  const double percent = std::clamp(std::round(Sensitivity() / 5) * 5 + step * 5, 5.0, 500.0);
  SetSensitivity(percent);
  Notice("Mouse sensitivity " + std::to_string(int(percent)) + "%");
}

void ToggleLimit() {
  const std::string now = Get("gowj_pace_hz");
  const bool unlocked = now.empty() || now == "0";
  if (!unlocked) g_saved_limit = now;
  const std::string next = unlocked ? g_saved_limit : "0";
  Set("gowj_pace_hz", next, false);
  Notice("Frame limit: " + LimitText(next));
}

// NVIDIA's own files, which the player has to bring.
bool HaveFile(const char* name) {
  std::error_code ec;
  const char* home = std::getenv("GOWJ_HOME");
  return std::filesystem::exists(name, ec) || (home && std::filesystem::exists(std::filesystem::path(home) / name, ec));
}
bool HaveNeuralModel() { static const bool have = HaveFile("nvngx_dlssnr.dll"); return have; }

// Stays in view, says why, and cannot be changed.
void Locked(const char* label, const char* file) {
  ImGui::BeginDisabled();
  Row(label, "LOCKED", false, false, false, false);
  ImGui::TextDisabled("  needs %s", file);
  ImGui::EndDisabled();
}

void DrawMenu(float top) {
  static const Option kLimits[] = {{"30 FPS", 30}, {"60 FPS", 60}, {"90 FPS", 90}, {"120 FPS", 120}, {"UNLOCKED", 1000}};
  static const Option kSoftness[] = {{"SHARPEST", 0}, {"SHARP", 0.25}, {"NORMAL", 0.5}, {"SOFT", 1}, {"SOFTEST", 2}};
  static const Name kUpscalers[] = {{"OFF", "off"}, {"AUTO", "auto"}, {"DLSS", "dlss"}, {"FSR", "fsr"}, {"FSR 3.1", "fsr3"}, {"XeSS", "xess"}};
  static const Name kLatency[] = {{"OFF", "off"}, {"ON", "on"}, {"BOOST", "boost"}};
  const float em = ImGui::GetFontSize(), margin = em / 2, width = em * 21.75f;
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  bool open = true;
  ImGui::SetNextWindowPos(ImVec2(display.x - margin, top), ImGuiCond_Always, ImVec2(1, 0));
  ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, std::max(display.y - top - margin, 0.0f)));
  if (ImGui::Begin("GEARS OF WAR: JUDGMENT    Insert: close###menu", &open,
                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
                       ImGuiWindowFlags_NoSavedSettings)) {
    Heading("PICTURE", true);
    const double hz = std::atof(Get("gowj_pace_hz").c_str());
    if (const int i = Choice("Frame limit", kLimits, 5, hz <= 0 ? 1000 : hz, 1); i >= 0) {
      const bool unlocked = i == 4;
      Set("gowj_pace_hz", unlocked ? "0" : std::to_string(int(kLimits[i].value)));
      Set("vsync", unlocked ? "false" : "true");
    }
    ChoiceOf("Upscaler", "gowj_upscaler", kUpscalers, 6, 0);
    if (const std::string status = Get("gowj_upscale_status"); !status.empty()) {
      ImGui::PushTextWrapPos(0);
      ImGui::TextDisabled("%s", status.c_str());
      ImGui::PopTextWrapPos();
    }
    // Only what the upscaler does not already do.
    if (Get("gowj_upscaler") == "off") {
      Toggle("Anti-aliasing (SMAA)", "gowj_smaa");
      Toggle("FSR 1 upscaling", "gowj_fsr");
    }
    if (const int i = Choice("Sharpness", kSoftness, 5, std::atof(Get("gowj_fsr_sharpness").c_str()), 2); i >= 0) {
      char value[16];
      std::snprintf(value, sizeof(value), "%.2f", kSoftness[i].value);
      Set("gowj_fsr_sharpness", value);
    }
    Toggle("Film grain", "gowj_film_grain");
    Toggle("HDR", "gowj_hdr");
    if (HaveNeuralModel()) Toggle("Neural rendering", "gowj_neural");
    else Locked("Neural rendering", "nvngx_dlssnr.dll");
    if (HaveNeuralModel() && Get("gowj_neural") == "true") {
      static const Option kStyle[] = {{"STYLE 1", 0}, {"STYLE 2", 1}, {"STYLE 3", 2}};
      static const Option kModel[] = {{"AUTOMATIC", 0}, {"ORIGINAL", 1}, {"OPTIMIZED", 2}};
      static const Option kStrength[] = {{"25%", 0.25}, {"50%", 0.5}, {"75%", 0.75}, {"100%", 1}, {"125%", 1.25}, {"150%", 1.5}, {"200%", 2}};
      static const Option kInput[] = {{"540 LINES", 540}, {"720 LINES", 720}, {"1080 LINES", 1080}, {"1440 LINES", 1440}, {"2160 LINES", 2160}};
      const auto pick = [](const char* label, const char* name, const Option* options, int count, int plain) {
        const int i = Choice(label, options, count, std::atof(Get(name).c_str()), plain);
        if (i < 0) return;
        char value[16];
        std::snprintf(value, sizeof(value), "%g", options[i].value);
        Set(name, value);
      };
      pick("Neural style", "gowj_neural_style", kStyle, 3, 0);
      pick("Neural model", "gowj_neural_preset", kModel, 3, 0);
      pick("Neural strength", "gowj_neural_strength", kStrength, 7, 3);
      pick("Neural input size", "gowj_neural_height", kInput, 5, 2);
    }
    // Switched on and off in the launcher: the window has to be made for it.
    const std::string made_up = Get("gowj_frame_generation_status");
    if (made_up.rfind("DLSS frame generation ", 0) == 0 && made_up.find("failed") == std::string::npos) {
      static const Option kPictures[] = {{"DLSS 2X", 2}, {"DLSS 3X", 3}, {"DLSS 4X", 4}};
      if (const int i = Choice("Frame generation", kPictures, 3, std::atof(Get("gowj_frame_generation_dlss").c_str()), 0); i >= 0)
        Set("gowj_frame_generation_dlss", std::to_string(int(kPictures[i].value)));
    }
    Heading("RESPONSE");
    ChoiceOf("Low latency", "gowj_low_latency", kLatency, 3, 1);
    Heading("MOUSE");
    char percent[16];
    const double sensitivity = Sensitivity();
    std::snprintf(percent, sizeof(percent), "%.0f%%", sensitivity);
    const int step = Row("Sensitivity", percent, std::abs(sensitivity - 100) > 0.5, sensitivity > 5, sensitivity < 500, true);
    if (step == 2) SetSensitivity(100);
    else if (step) SetSensitivity(std::clamp(std::round(sensitivity / 5) * 5 + step * 5, 5.0, 500.0));
    Toggle("Invert vertical look", "mnk_invert_y");
    Heading("SOUND");
    Toggle("Mute", "audio_mute");
    Heading("PERFORMANCE OVERLAY");
    Toggle("Show at start", "gowj_show_fps");
    ImGui::Separator();
    ImGui::TextDisabled("More settings are in the launcher.");
  }
  ImGui::End();
  if (!open) g_menu = false;
}

// Pictures a second on the screen with frame generation, 0 without it.
double ShownRate(double now) {
  static uint32_t last = 0;
  static double at = 0, rate = 0;
  if (now - at >= 500) {
    const uint32_t shown = GowjPicturesShown();
    rate = shown && last && now - at < 2000 ? (shown - last) * 1000.0 / (now - at) : 0;
    last = shown;
    at = now;
  }
  return rate;
}

// Top right, half transparent: the frame rate, and with the second press of F12 the lows and a graph.
float DrawPerformance() {
  static FrameStats::Summary shown;
  static double updated = 0;
  const double now = NowMs();
  if (now - updated >= 100) {
    updated = now;
    shown = g_stats.Get(now);
  }
  const bool expanded = g_performance == Performance::kExpanded;
  const double on_screen = ShownRate(now);  // the game's own frames are the smaller number then
  const float em = ImGui::GetFontSize(), margin = em / 2;
  ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - margin, margin), ImGuiCond_Always, ImVec2(1, 0));
  ImGui::SetNextWindowSize(ImVec2(em * (expanded ? 25.0f : on_screen > 0 ? 20.0f : 15.0f), 0));
  ImGui::SetNextWindowBgAlpha(0.6f);
  ImGui::Begin("##performance", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
  // Fixed columns, so that a longer number does not move its neighbours.
  ImGui::Text("%.0f FPS", on_screen > 0 ? on_screen : shown.fps);
  ImGui::SameLine(em * 4.6f);
  if (on_screen > 0) ImGui::Text(expanded ? "game %.0f" : "%.0f from the game", shown.fps);
  else ImGui::Text("%.1f ms", shown.frame_ms);
  if (expanded) {
    ImGui::SameLine(em * 8.6f);
    if (shown.lows_ready) ImGui::Text("1%% low %.0f", shown.low1);
    else ImGui::TextUnformatted("1% low --");
    ImGui::SameLine(em * 13.6f);
    if (shown.lows_ready) ImGui::Text("0.1%% low %.0f", shown.low01);
    else ImGui::TextUnformatted("0.1% low --");
  }
  const char* hint = expanded ? "F12: hide" : "F12: more";
  ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(hint).x);
  ImGui::TextDisabled("%s", hint);
  if (expanded) {
    const auto times = g_stats.Recent(240);
    ImGui::PlotLines("##times", times.data(), int(times.size()), 0, nullptr, 0, 50, ImVec2(-1, em * 2.6f));
    ImGui::TextDisabled("Frame times, 0 to 50 ms    Screen %ux%u", g_back_w, g_back_h);
    ImGui::TextDisabled("Frame limit: %s", LimitText(Get("gowj_pace_hz")).c_str());
    for (const std::string& line : {rex::glue::QualityOverlayLine(), Get("gowj_upscale_status"), Get("gowj_frame_generation_status")}) {
      if (!line.empty()) ImGui::TextDisabled("%s", line.c_str());
    }
  }
  const float bottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
  ImGui::End();
  return bottom + margin;
}

float DrawNotice(float top) {
  const float margin = ImGui::GetFontSize() / 2;
  ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - margin, top), ImGuiCond_Always, ImVec2(1, 0));
  ImGui::SetNextWindowBgAlpha(0.6f);
  ImGui::Begin("##notice", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
  ImGui::TextUnformatted(g_notice.c_str());
  const float bottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
  ImGui::End();
  return bottom + margin;
}

// ---- D3D12 ----

void WaitIdle() {
  if (r.fence && r.fence->GetCompletedValue() < r.value) {
    r.fence->SetEventOnCompletion(r.value, r.event);
    WaitForSingleObject(r.event, 2000);
  }
}

void Stop() {
  WaitIdle();
  if (r.ready) ImGui_ImplDX12_Shutdown();
  if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
  if (r.event) CloseHandle(r.event);
  r = Renderer{};
}

void AllocSrv(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
  UINT i = 0;
  while (i + 1 < kDescriptors && r.srv_used[i]) ++i;
  r.srv_used[i] = true;
  *cpu = r.srv->GetCPUDescriptorHandleForHeapStart();
  *gpu = r.srv->GetGPUDescriptorHandleForHeapStart();
  cpu->ptr += SIZE_T(i) * r.srv_size;
  gpu->ptr += UINT64(i) * r.srv_size;
}

void FreeSrv(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
  r.srv_used[(cpu.ptr - r.srv->GetCPUDescriptorHandleForHeapStart().ptr) / r.srv_size] = false;
}

bool Start(ID3D12CommandQueue* queue, const DXGI_SWAP_CHAIN_DESC1& desc) {
  r.queue = queue;
  r.format = desc.Format;
  r.height = desc.Height;
  if (FAILED(queue->GetDevice(IID_PPV_ARGS(&r.device)))) return false;
  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kDescriptors, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.srv)))) return false;
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  if (FAILED(r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.rtv)))) return false;
  r.srv_size = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  for (auto& a : r.alloc) {
    if (FAILED(r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
  }
  if (FAILED(r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.alloc[0].Get(), nullptr, IID_PPV_ARGS(&r.list))) ||
      FAILED(r.list->Close()) || FAILED(r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r.fence)))) {
    return false;
  }
  r.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
  const float scale = 1.5f * std::clamp(float(desc.Height) / 1080, 0.67f, 2.0f);
  char windows[MAX_PATH] = {};
  GetWindowsDirectoryA(windows, MAX_PATH);
  const std::string font = std::string(windows) + "\\Fonts\\bahnschrift.ttf";
  if (GetFileAttributesA(font.c_str()) == INVALID_FILE_ATTRIBUTES || !io.Fonts->AddFontFromFileTTF(font.c_str(), 18 * scale)) {
    ImFontConfig config;
    config.SizePixels = 18 * scale;
    io.Fonts->AddFontDefault(&config);
  }
  ApplyStyle(scale);

  ImGui_ImplDX12_InitInfo info;
  info.Device = r.device.Get();
  info.CommandQueue = queue;
  info.NumFramesInFlight = kFrames;
  info.RTVFormat = desc.Format;
  info.SrvDescriptorHeap = r.srv.Get();
  info.SrvDescriptorAllocFn = AllocSrv;
  info.SrvDescriptorFreeFn = FreeSrv;
  r.ready = ImGui_ImplDX12_Init(&info);
  return r.ready;
}

ImGuiKey ToImGui(VirtualKey key) {
  switch (key) {
    case VirtualKey::kUp: return ImGuiKey_UpArrow;
    case VirtualKey::kDown: return ImGuiKey_DownArrow;
    case VirtualKey::kLeft: return ImGuiKey_LeftArrow;
    case VirtualKey::kRight: return ImGuiKey_RightArrow;
    case VirtualKey::kReturn: return ImGuiKey_Enter;
    case VirtualKey::kSpace: return ImGuiKey_Space;
    default: return ImGuiKey_None;
  }
}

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
    default: {
      if (!menu) return false;
      const ImGuiKey k = ToImGui(key);
      std::lock_guard lock(g_mu);
      if (k != ImGuiKey_None && r.ready) ImGui::GetIO().AddKeyEvent(k, down);
      return down;  // a release also goes to the game, which may have seen the press
    }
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
  if (!g_menu && r.ready) {  // nothing may stay pressed in the closed menu
    ImGui::GetIO().ClearInputKeys();
    ImGui::GetIO().ClearInputMouse();
  }
  return true;
}

void OverlayMouse(int x, int y) {
  std::lock_guard lock(g_mu);
  if (!r.ready || !g_client_w || !g_client_h) return;
  ImGui::GetIO().AddMousePosEvent(float(x) * g_back_w / g_client_w, float(y) * g_back_h / g_client_h);
}

void OverlayMouseButton(int button, bool down) {
  std::lock_guard lock(g_mu);
  if (r.ready) ImGui::GetIO().AddMouseButtonEvent(button, down);
}

void OverlayMouseWheel(float detents) {
  std::lock_guard lock(g_mu);
  if (r.ready) ImGui::GetIO().AddMouseWheelEvent(0, detents);
}

void OverlayRender(IDXGISwapChain3* chain, ID3D12CommandQueue* queue) {
  std::lock_guard lock(g_mu);
  if (!g_performance_set) {
    g_performance_set = true;
    if (REXCVAR_GET(gowj_show_fps)) g_performance = Performance::kCompact;
  }
  const bool notice = NowMs() < g_notice_until;
  if (r.failed || !queue || (g_performance == Performance::kHidden && !g_menu && !notice)) return;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (FAILED(chain->GetDesc1(&desc))) return;
  if (r.ready && (r.queue.Get() != queue || r.format != desc.Format || r.height != desc.Height)) Stop();
  if (!r.ready && !Start(queue, desc)) {
    REXLOG_WARN("performance overlay and menu unavailable");
    Stop();
    r.failed = true;
    g_menu = false;
    return;
  }
  ComPtr<ID3D12Resource> back;
  if (FAILED(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)))) return;
  g_back_w = desc.Width;
  g_back_h = desc.Height;
  HWND window = nullptr;
  RECT client{};
  if (SUCCEEDED(chain->GetHwnd(&window)) && GetClientRect(window, &client)) {
    g_client_w = UINT(client.right);
    g_client_h = UINT(client.bottom);
  }

  const UINT f = r.frame;
  r.frame = (f + 1) % kFrames;
  if (r.fence->GetCompletedValue() < r.frame_value[f]) {
    r.fence->SetEventOnCompletion(r.frame_value[f], r.event);
    WaitForSingleObject(r.event, 1000);
  }

  ImGuiIO& io = ImGui::GetIO();
  static double last = 0;
  const double now = NowMs();
  io.DisplaySize = ImVec2(float(desc.Width), float(desc.Height));
  io.DeltaTime = float(std::clamp((now - last) / 1000, 0.0001, 0.1));
  last = now;
  ImGui_ImplDX12_NewFrame();
  ImGui::NewFrame();
  float top = ImGui::GetFontSize() / 2;
  if (g_performance != Performance::kHidden) top = DrawPerformance();
  if (notice) top = DrawNotice(top);
  if (g_menu) DrawMenu(top);
  ImGui::Render();

  r.alloc[f]->Reset();
  r.list->Reset(r.alloc[f].Get(), nullptr);
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {back.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
  r.list->ResourceBarrier(1, &b);
  const auto rtv = r.rtv->GetCPUDescriptorHandleForHeapStart();
  r.device->CreateRenderTargetView(back.Get(), nullptr, rtv);
  r.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  ID3D12DescriptorHeap* heaps[] = {r.srv.Get()};
  r.list->SetDescriptorHeaps(1, heaps);
  ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), r.list.Get());
  std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
  r.list->ResourceBarrier(1, &b);
  if (FAILED(r.list->Close())) return;
  ID3D12CommandList* lists[] = {r.list.Get()};
  queue->ExecuteCommandLists(1, lists);
  queue->Signal(r.fence.Get(), ++r.value);
  r.frame_value[f] = r.value;
}

}  // namespace rex::glue
