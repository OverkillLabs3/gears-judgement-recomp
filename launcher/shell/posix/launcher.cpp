// The launcher for Linux and macOS. The same launcher.json, pages and look as the Windows one
// (MainWindow.xaml.cs), drawn with SDL3 and Dear ImGui.
//
//   LAUNCHER_ROOT   folder for settings, saves and logs   (default: the current folder)
//   LAUNCHER_DATA   folder with launcher.json, art and fonts (default: <root>/launcher)
//   LAUNCHER_START  program to start instead of the one in launcher.json
//   --play          starts the game at once      --shots <folder>  pictures of every page, then closes
//   --check         reads and saves the settings without a window

#include <SDL3/SDL.h>

#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <thread>

#include "config.hpp"
#include "updater.hpp"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#include "stb_image.h"

namespace {

constexpr ImU32 Accent = IM_COL32(0xED, 0x2B, 0x38, 255), Text = IM_COL32(0xF2, 0xF2, 0xF4, 255), Muted = IM_COL32(0x8B, 0x93, 0xA1, 255),
                Line = IM_COL32(0x31, 0x31, 0x34, 255), Field = IM_COL32(0x20, 0x20, 0x24, 0xD0), FieldHover = IM_COL32(0x2B, 0x2B, 0x30, 0xF0),
                Good = IM_COL32(0x5A, 0xC8, 0x78, 255), Warn = IM_COL32(0xF0, 0xAA, 0x3C, 255), LogoGrey = IM_COL32(0x50, 0x50, 0x54, 255),
                Side = IM_COL32(0x11, 0x11, 0x11, 255), Edge = IM_COL32(0x39, 0x39, 0x40, 255);
constexpr float SideWidth = 228, FooterHeight = 76, ColumnWidth = 320, ColumnGap = 40;

struct Picture {
    SDL_Texture* texture = nullptr;
    float width = 0, height = 0;
};

struct Launcher {
    Game game;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    ImFont *body = nullptr, *heading = nullptr;
    std::map<std::string, Picture> pictures;
    std::string folder, status, hover, captureId;
    bool statusProblem = false, dirty = false, captureAdds = false, askSave = false, quit = false;
    int page = 0;
    pid_t child = 0;
    Uint64 started = 0;
    std::mutex chosenMutex;
    std::string chosen;  // written by the folder dialog, on a thread of its choice
    std::thread updating;  // looks for a release, later installs it; `update` and `updateError` are its results
    enum class Update { None, Checking, Found, Installing, Installed } updateState = Update::None;
    std::atomic<bool> updateDone{false};
    std::atomic<int> updatePercent{0};
    std::optional<updater::Release> update;
    std::string updateError;

    void Say(std::string text, bool problem = false) { status = std::move(text); statusProblem = problem; }
    void Changed() { dirty = true; Say("Unsaved changes"); }
    bool Save() {
        try {
            game.Save();
            dirty = false;
            Say("Saved.");
            return true;
        } catch (const std::exception& e) {
            Say(std::string("The settings could not be saved: ") + e.what(), true);
            return false;
        }
    }

    // Black and white pictures of the game behind a dark layer.
    const Picture& Art(const std::string& name) {
        if (const auto found = pictures.find(name); found != pictures.end()) return found->second;
        Picture picture;
        int w = 0, h = 0, channels = 0;
        if (stbi_uc* grey = stbi_load((game.data / "art" / (name + ".jpg")).c_str(), &w, &h, &channels, 1)) {
            std::vector<Uint32> pixels(size_t(w) * size_t(h));
            for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = 0xFF000000u | Uint32(grey[i]) * 0x010101u;
            stbi_image_free(grey);
            picture.texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
            if (picture.texture) SDL_UpdateTexture(picture.texture, nullptr, pixels.data(), w * 4);
            picture.width = float(w);
            picture.height = float(h);
        }
        return pictures[name] = picture;
    }
    void DrawArt(const std::string& name, ImVec2 min, ImVec2 max) {
        const Picture& p = Art(name);
        if (!p.texture) return;
        const float w = max.x - min.x, h = max.y - min.y, scale = std::max(w / p.width, h / p.height);
        const float u = w / (p.width * scale) / 2, v = h / (p.height * scale) / 2;
        ImGui::GetWindowDrawList()->AddImage(ImTextureID(intptr_t(p.texture)), min, max, {0.5f - u, 0.5f - v}, {0.5f + u, 0.5f + v}, IM_COL32(255, 255, 255, 41));
    }

    // ---- pieces ------------------------------------------------------------------------------------------

    static float Em() { return ImGui::GetStyle().FontScaleDpi; }  // one design pixel
    float S(float pixels) const { return pixels * Em(); }
    ImVec2 Size(ImFont* font, float size, const std::string& text, float wrap = 0) const { return font->CalcTextSizeA(S(size), FLT_MAX, S(wrap), text.c_str()); }
    void Put(ImFont* font, float size, ImVec2 at, ImU32 color, const std::string& text, float wrap = 0) const {
        ImGui::GetWindowDrawList()->AddText(font, S(size), at, color, text.c_str(), nullptr, S(wrap));
    }
    std::string Fitted(ImFont* font, float size, std::string text, float width) const {
        if (Size(font, size, text).x <= S(width)) return text;
        while (!text.empty() && Size(font, size, text + "...").x > S(width)) {
            do text.pop_back(); while (!text.empty() && (text.back() & 0xC0) == 0x80);
        }
        return text + "...";
    }
    bool Button(const char* id, const std::string& text, ImVec2 at, ImVec2 size, ImU32 fill, ImU32 color = Text, bool enabled = true, ImFont* font = nullptr, float fontSize = 13, bool left = false) {
        ImGui::SetCursorScreenPos(at);
        ImGui::BeginDisabled(!enabled);
        const bool pressed = ImGui::InvisibleButton(id, {S(size.x), S(size.y)}, ImGuiButtonFlags_EnableNav);
        ImGui::EndDisabled();
        const bool hot = enabled && ImGui::IsItemHovered();
        auto* draw = ImGui::GetWindowDrawList();
        const ImVec2 to{at.x + S(size.x), at.y + S(size.y)};
        draw->AddRectFilled(at, to, fill);
        if (hot) draw->AddRectFilled(at, to, IM_COL32(255, 255, 255, 22));
        if (!enabled) draw->AddRectFilled(at, to, IM_COL32(0x11, 0x11, 0x14, 150));
        if (!font) font = body;
        const ImVec2 t = Size(font, fontSize, text);
        Put(font, fontSize, {left ? at.x + S(10) : (at.x + to.x - t.x) / 2, (at.y + to.y - t.y) / 2}, enabled ? color : Muted, text);
        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        return pressed && enabled;
    }
    // A cup with a heart, 23 by 18.
    void Cup(ImVec2 at) const {
        auto* draw = ImGui::GetWindowDrawList();
        const auto p = [&](float x, float y) { return ImVec2(at.x + S(x), at.y + S(y)); };
        draw->PathArcTo(p(18, 7), S(3.6f), -1.57f, 1.57f, 16);
        draw->PathStroke(Text, 0, S(2));
        draw->AddRectFilled(p(0, 1), p(18, 17), Text, S(5), ImDrawFlags_RoundCornersBottom);
        draw->AddCircleFilled(p(6.9f, 7), S(2.4f), Accent, 16);
        draw->AddCircleFilled(p(11.1f, 7), S(2.4f), Accent, 16);
        draw->AddTriangleFilled(p(4.9f, 8.3f), p(13.1f, 8.3f), p(9, 13), Accent);
    }
    void Section(const std::string& title, ImVec2 at) const {
        ImGui::GetWindowDrawList()->AddRectFilled(at, {at.x + S(3), at.y + S(38)}, Accent);
        Put(heading, 15, {at.x + S(20), at.y + (S(38) - Size(heading, 15, title).y) / 2}, Text, title);
    }

    // One setting, `width` wide. Returns its height, both in design pixels.
    float Row(Setting& s, ImVec2 at, float width, bool quick) {
        auto* draw = ImGui::GetWindowDrawList();
        ImGui::PushID(s.id.c_str());
        const bool oneLine = s.kind == "toggle" || s.kind == "keys";
        const float height = oneLine ? 46 : s.kind == "slider" ? 66 : 86;
        const ImVec2 end{at.x + S(width), at.y + S(height)};
        if (!quick) draw->AddLine({at.x, end.y}, end, Line);
        const float labelY = at.y + S(oneLine ? 14 : 8);
        Put(body, 14, {at.x, labelY}, Text, Fitted(body, 14, s.label, oneLine ? width - 135 : width));
        if (s.kind == "toggle") {
            const ImVec2 box{end.x - S(44), at.y + S(12)}, to{end.x, at.y + S(34)};
            ImGui::SetCursorScreenPos(at);
            if (ImGui::InvisibleButton("toggle", {S(width), S(height - 2)}, ImGuiButtonFlags_EnableNav)) { s.selected = s.selected == 1 ? 0 : 1; Changed(); }
            const bool on = s.selected == 1;
            draw->AddRectFilled(box, to, on ? Accent : ImGui::IsItemHovered() ? FieldHover : Field);
            draw->AddRect(box, to, on ? Accent : Edge);
            const float x = on ? to.x - S(20) : box.x + S(3);
            draw->AddRectFilled({x, box.y + S(3)}, {x + S(17), to.y - S(3)}, on ? Text : Muted);
        } else if (s.kind == "slider") {
            const std::string shown = s.Number(s.value) + s.unit;
            Put(body, 14, {end.x - Size(body, 14, shown).x, labelY}, Text, shown);
            const float y = at.y + S(43);
            ImGui::SetCursorScreenPos({at.x, y - S(10)});
            ImGui::InvisibleButton("slider", {S(width), S(20)}, ImGuiButtonFlags_EnableNav);
            double next = s.value;
            if (ImGui::IsItemActive() && ImGui::IsMouseDown(0)) next = s.minimum + (s.maximum - s.minimum) * std::clamp((ImGui::GetIO().MousePos.x - at.x) / S(width), 0.0f, 1.0f);
            if (ImGui::IsItemFocused()) {
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) next -= s.step;
                if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) next += s.step;
            }
            next = std::clamp(std::round(next / s.step) * s.step, s.minimum, s.maximum);
            if (std::abs(next - s.value) > s.step / 2) { s.value = next; Changed(); }
            const float x = at.x + S(width) * float((s.value - s.minimum) / (s.maximum - s.minimum));
            draw->AddRectFilled({at.x, y - S(2)}, {end.x, y + S(2)}, Edge);
            draw->AddRectFilled({at.x, y - S(2)}, {x, y + S(2)}, Accent);
            draw->AddRectFilled({x - S(5), y - S(9)}, {x + S(5), y + S(9)}, Text);
        } else if (s.kind == "keys") {
            const bool waiting = captureId == s.id;
            std::vector<std::string> names;
            for (const auto& k : s.keys) names.push_back(Friendly(k));
            const std::string shown = waiting ? (captureAdds ? "Key to add..." : "Press a key...") : names.empty() ? "(none)" : Setting::Join(names, ", ");
            if (Button("keys", Fitted(body, 12, shown, 114), {end.x - S(130), at.y + S(10)}, {130, 26}, waiting ? Accent : Field, Text, true, body, 12) && !waiting) Capture(s.id, false);
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && captureId.empty()) Capture(s.id, true);
        } else {
            const bool custom = s.selected < 0;
            const std::string shown = custom ? "Custom (set in the settings file)" : s.options[size_t(s.selected)].text;
            const ImVec2 box{at.x, at.y + S(36)};
            if (Button("choice", Fitted(body, 14, shown, width - 40), box, {width, 38}, Field, Text, true, body, 14, true)) ImGui::OpenPopup("options");
            const ImVec2 tip{end.x - S(18), box.y + S(22)};
            draw->AddTriangleFilled({tip.x - S(5), tip.y - S(5)}, {tip.x + S(5), tip.y - S(5)}, tip, Muted);
            ImGui::SetNextWindowPos({box.x, box.y + S(38)});
            ImGui::SetNextWindowSize({S(width), 0});
            if (ImGui::BeginPopup("options")) {
                ImGui::PushFont(body, 14);
                for (size_t i = 0; i < s.options.size(); ++i) {
                    if (ImGui::Selectable(s.options[i].text.c_str(), int(i) == s.selected, 0, {0, S(26)}) && int(i) != s.selected) { s.selected = int(i); Changed(); }
                }
                ImGui::PopFont();
                ImGui::EndPopup();
            }
        }
        if (ImGui::IsMouseHoveringRect(at, end) && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) hover = s.hint;
        ImGui::PopID();
        return height;
    }

    // ---- keys ------------------------------------------------------------------------------------------------

    static std::string Friendly(const std::string& name) {
        static const std::map<std::string, std::string> names{{"SpaceBar", "Space"}, {"LeftControl", "Left Ctrl"}, {"RightControl", "Right Ctrl"}, {"LeftShift", "Left Shift"}, {"RightShift", "Right Shift"}, {"LeftAlt", "Left Alt"}, {"RightAlt", "Right Alt"},
            {"LeftMouseButton", "Left click"}, {"RightMouseButton", "Right click"}, {"MiddleMouseButton", "Middle click"}, {"ThumbMouseButton", "Mouse 4"}, {"ThumbMouseButton2", "Mouse 5"}, {"MouseScrollUp", "Wheel up"}, {"MouseScrollDown", "Wheel down"},
            {"One", "1"}, {"Two", "2"}, {"Three", "3"}, {"Four", "4"}, {"Five", "5"}, {"Six", "6"}, {"Seven", "7"}, {"Eight", "8"}, {"Nine", "9"}, {"Zero", "0"}, {"Slash", "/"}, {"Backslash", "\\"}, {"Comma", ","}, {"Period", "."},
            {"Semicolon", ";"}, {"Quote", "'"}, {"LeftBracket", "["}, {"RightBracket", "]"}, {"Equals", "="}, {"Underscore", "-"}};
        const auto found = names.find(name);
        return found == names.end() ? name : found->second;
    }
    // By place on the keyboard, as the game reads them.
    static std::string NameOf(SDL_Scancode code) {
        if (code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_Z) return std::string(1, char('A' + code - SDL_SCANCODE_A));
        if (code >= SDL_SCANCODE_F1 && code <= SDL_SCANCODE_F12) return "F" + std::to_string(code - SDL_SCANCODE_F1 + 1);
        static const char* const digits[] = {"One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight", "Nine", "Zero"};
        if (code >= SDL_SCANCODE_1 && code <= SDL_SCANCODE_0) return digits[code - SDL_SCANCODE_1];
        if (code >= SDL_SCANCODE_KP_1 && code <= SDL_SCANCODE_KP_0) return std::string("NumPad") + digits[code - SDL_SCANCODE_KP_1];
        switch (code) {
            case SDL_SCANCODE_SPACE: return "SpaceBar"; case SDL_SCANCODE_LSHIFT: return "LeftShift"; case SDL_SCANCODE_RSHIFT: return "RightShift";
            case SDL_SCANCODE_LCTRL: return "LeftControl"; case SDL_SCANCODE_RCTRL: return "RightControl"; case SDL_SCANCODE_LALT: return "LeftAlt"; case SDL_SCANCODE_RALT: return "RightAlt";
            case SDL_SCANCODE_TAB: return "Tab"; case SDL_SCANCODE_RETURN: return "Enter"; case SDL_SCANCODE_BACKSPACE: return "BackSpace"; case SDL_SCANCODE_CAPSLOCK: return "CapsLock";
            case SDL_SCANCODE_UP: return "Up"; case SDL_SCANCODE_DOWN: return "Down"; case SDL_SCANCODE_LEFT: return "Left"; case SDL_SCANCODE_RIGHT: return "Right";
            case SDL_SCANCODE_INSERT: return "Insert"; case SDL_SCANCODE_HOME: return "Home"; case SDL_SCANCODE_END: return "End"; case SDL_SCANCODE_PAGEUP: return "PageUp"; case SDL_SCANCODE_PAGEDOWN: return "PageDown";
            case SDL_SCANCODE_SLASH: return "Slash"; case SDL_SCANCODE_BACKSLASH: return "Backslash"; case SDL_SCANCODE_COMMA: return "Comma"; case SDL_SCANCODE_PERIOD: return "Period";
            case SDL_SCANCODE_SEMICOLON: return "Semicolon"; case SDL_SCANCODE_APOSTROPHE: return "Quote"; case SDL_SCANCODE_LEFTBRACKET: return "LeftBracket"; case SDL_SCANCODE_RIGHTBRACKET: return "RightBracket";
            case SDL_SCANCODE_EQUALS: return "Equals"; case SDL_SCANCODE_MINUS: return "Underscore"; case SDL_SCANCODE_KP_MULTIPLY: return "Multiply"; case SDL_SCANCODE_KP_PLUS: return "Add";
            case SDL_SCANCODE_KP_MINUS: return "Subtract"; case SDL_SCANCODE_KP_PERIOD: return "Decimal"; case SDL_SCANCODE_KP_DIVIDE: return "Divide";
            default: return "";
        }
    }
    void Capture(const std::string& id, bool add) { captureId = id; captureAdds = add; }
    void Captured(const std::string& name) {
        Setting* const target = game.Find(captureId);
        // A key does one thing: whatever had it loses it.
        game.ForEach([&](Setting& s) { if (s.kind == "keys" && &s != target) std::erase(s.keys, name); });
        if (!captureAdds) target->keys.clear();
        if (!name.empty() && std::find(target->keys.begin(), target->keys.end(), name) == target->keys.end()) target->keys.push_back(name);
        captureId.clear();
        Changed();
    }
    // True when a running key capture used the event.
    bool CaptureEvent(const SDL_Event& e) {
        if (captureId.empty()) return false;
        if (e.type == SDL_EVENT_KEY_DOWN) {
            if (e.key.scancode == SDL_SCANCODE_ESCAPE) captureId.clear();
            else if (e.key.scancode == SDL_SCANCODE_DELETE) Captured("");
            else if (const std::string name = NameOf(e.key.scancode); !name.empty()) Captured(name);
            return true;
        }
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            Captured(e.button.button == SDL_BUTTON_LEFT ? "LeftMouseButton" : e.button.button == SDL_BUTTON_RIGHT ? "RightMouseButton" : e.button.button == SDL_BUTTON_MIDDLE ? "MiddleMouseButton" : e.button.button == SDL_BUTTON_X1 ? "ThumbMouseButton" : "ThumbMouseButton2");
            return true;
        }
        if (e.type == SDL_EVENT_MOUSE_WHEEL && e.wheel.y != 0) { Captured(e.wheel.y > 0 ? "MouseScrollUp" : "MouseScrollDown"); return true; }
        return false;
    }

    // ---- pages -----------------------------------------------------------------------------------------------

    void Home(ImVec2 at, float width) {
        const std::string problem = game.Problem(folder);
        const float content = std::min(width - 72, 760.0f), x = at.x + S((width - content) / 2), column = (content - ColumnGap) / 2;
        float y = at.y + S(16);
        for (const auto& line : game.logo) { Put(heading, 62, {x, y}, LogoGrey, line); y += S(58); }
        std::string tagline = game.tagline;
        for (char& c : tagline) c = char(std::toupper(static_cast<unsigned char>(c)));
        Put(heading, 21, {x, y + S(16)}, Text, tagline);
        y += S(76);

        auto* draw = ImGui::GetWindowDrawList();
        Section("GAME STATUS", {x, y});
        const auto fact = [&](const char* name, const std::string& value, ImU32 color, float row) {
            const float top = y + S(50 + row * 35);
            Put(body, 14, {x + S(20), top + S(9)}, Muted, name);
            Put(body, 14, {x + S(125), top + S(9)}, color, Fitted(body, 14, value, column - 125));
            draw->AddLine({x + S(20), top + S(35)}, {x + S(column), top + S(35)}, Line);
        };
        fact("Game files", problem.empty() ? "Found" : "Needs attention", problem.empty() ? Good : Warn, 0);
        fact("Renderer", game.renderer, Text, 1);
        fact("Version", game.version.empty() ? "Development" : game.version, Text, 2);
        if (Button("play", "PLAY", {x + S(20), y + S(179)}, {column - 20, 46}, Accent, Text, problem.empty(), heading, 22)) Play();

        const float right = x + S(column + ColumnGap);
        Section("GAME FILES", {right, y});
        Put(body, 14, {right + S(20), y + S(52)}, Muted, game.filesLabel);
        const float field = column - 20 - (game.pathFile.empty() ? 0 : 84);
        const ImVec2 box{right + S(20), y + S(78)}, to{box.x + S(field), box.y + S(38)};
        draw->AddRectFilled(box, to, Field);
        draw->AddRectFilled(box, {box.x + S(3), to.y}, problem.empty() ? Good : Warn);
        Put(body, 13, {box.x + S(12), box.y + S(11)}, Text, Fitted(body, 13, folder.empty() ? "(not chosen)" : folder, field - 24));
        if (!game.pathFile.empty() && Button("browse", "Browse", {to.x + S(8), box.y}, {76, 38}, Field)) {
            SDL_ShowOpenFolderDialog([](void* self, const char* const* files, int) {
                auto* l = static_cast<Launcher*>(self);
                std::lock_guard lock(l->chosenMutex);
                if (files && files[0]) l->chosen = files[0];
            }, this, window, folder.empty() ? nullptr : folder.c_str(), false);
        }
        if (!problem.empty()) Put(body, 12, {right + S(20), y + S(128)}, Warn, problem + "\n" + game.filesHelp, column - 20);
        y += S(262);

        if (!game.quick.empty()) {
            const std::string title = "QUICK SETTINGS";
            Put(heading, 16, {x + (S(content) - Size(heading, 16, title).x) / 2, y}, Text, title);
            y += S(28);
            const float each = content / float(game.quick.size());
            for (size_t i = 0; i < game.quick.size(); ++i) Row(*game.Find(game.quick[i]), {x + S(each * float(i) + 6), y}, each - 12, true);
            y += S(96);
        }
        ImGui::SetCursorScreenPos({at.x, y});
        ImGui::Dummy({1, 1});
    }

    void Settings(Page& shown, ImVec2 at, float width) {
        std::string title = shown.name;
        for (char& c : title) c = char(std::toupper(static_cast<unsigned char>(c)));
        Put(heading, 32, {at.x + (S(width) - Size(heading, 32, title).x) / 2, at.y + S(26)}, Text, title);
        Put(body, 15, {at.x + (S(width) - Size(body, 15, shown.hint).x) / 2, at.y + S(72)}, Muted, shown.hint);
        const int columns = std::min(std::clamp(int((width - 72 + ColumnGap) / (ColumnWidth + ColumnGap)), 1, 3), int(shown.cards.size()));
        const float left = (width - (float(columns) * (ColumnWidth + ColumnGap) - ColumnGap)) / 2;
        std::vector<float> heights(size_t(columns), 0.0f);
        for (auto& card : shown.cards) {
            const size_t c = size_t(std::min_element(heights.begin(), heights.end()) - heights.begin());
            const ImVec2 top{at.x + S(left + float(c) * (ColumnWidth + ColumnGap)), at.y + S(122 + heights[c])};
            std::string name = card.title;
            for (char& ch : name) ch = char(std::toupper(static_cast<unsigned char>(ch)));
            Section(name, top);
            float y = 50;
            for (auto& s : card.settings) y += Row(s, {top.x + S(20), top.y + S(y)}, ColumnWidth - 20, false);
            if (!card.note.empty()) {
                Put(body, 12, {top.x + S(20), top.y + S(y + 8)}, Muted, card.note, ColumnWidth - 20);
                y += 8 + Size(body, 12, card.note, ColumnWidth - 20).y / Em();
            }
            heights[c] += y + 26;
        }
        ImGui::SetCursorScreenPos({at.x, at.y + S(130 + *std::max_element(heights.begin(), heights.end()))});
        ImGui::Dummy({1, 1});
    }

    void ResetPage() {
        if (page == 0) for (const auto& id : game.quick) game.Find(id)->Reset();
        else for (auto& c : game.pages[size_t(page - 1)].cards) for (auto& s : c.settings) s.Reset();
        dirty = true;
        Say("Defaults restored on this page. Unsaved changes.");
    }

    void Frame() {
        {
            std::lock_guard lock(chosenMutex);
            if (!chosen.empty()) {
                folder = std::move(chosen);
                chosen.clear();
                if (game.Problem(folder).empty()) {
                    std::ofstream out(game.root / game.pathFile);
                    out << folder << "\n";
                    out.flush();
                    if (out) Say("Game folder saved.");
                    else Say("The folder could not be remembered.", true);
                }
            }
        }
        const ImGuiViewport* v = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(v->Pos);
        ImGui::SetNextWindowSize(v->Size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        auto* draw = ImGui::GetWindowDrawList();
        const float w = v->Size.x / Em(), h = v->Size.y / Em();
        const ImVec2 o = v->Pos;
        if (child != 0 || updateState == Update::Installing) {
            Loading(o, w, h);
            ImGui::End();
            return;
        }
        DrawArt(page == 0 ? "play" : game.pages[size_t(page - 1)].background, {o.x + S(SideWidth), o.y}, {o.x + v->Size.x, o.y + v->Size.y});
        draw->AddRectFilled(o, {o.x + S(SideWidth), o.y + v->Size.y}, Side);
        draw->AddLine({o.x + S(SideWidth), o.y}, {o.x + S(SideWidth), o.y + v->Size.y}, Edge);
        std::string title = game.name;
        for (char& c : title) c = char(std::toupper(static_cast<unsigned char>(c)));
        float titleSize = 19;
        while (titleSize > 12 && Size(heading, titleSize, title).x > S(SideWidth - 28)) titleSize -= 0.5f;
        Put(heading, titleSize, {o.x + S(18), o.y + S(20)}, Accent, title);

        const float navHeight = 47 * float(game.pages.size() + 1);
        for (int i = 0; i <= int(game.pages.size()); ++i) {
            std::string name = i == 0 ? "PLAY" : game.pages[size_t(i - 1)].name;
            for (char& c : name) c = char(std::toupper(static_cast<unsigned char>(c)));
            const ImVec2 at{o.x + S(16), o.y + S((h - navHeight) / 2 + 47 * float(i))};
            ImGui::PushID(i);
            if (Button("tab", "", at, {SideWidth - 32, 38}, i == page ? Accent : IM_COL32(0, 0, 0, 0))) { page = i; captureId.clear(); }
            ImGui::PopID();
            char number[16];
            std::snprintf(number, sizeof(number), "%02d", i + 1);
            Put(heading, 12, {at.x + S(14), at.y + S(12)}, i == page ? Text : Muted, number);
            Put(heading, 16, {at.x + S(44), at.y + S(10)}, Text, name);
        }
        if (!game.support.empty()) {
            const ImVec2 at{o.x + S(16), o.y + S(h - 57)};
            if (Button("support", "", at, {48, 38}, IM_COL32(0, 0, 0, 0))) SDL_OpenURL(game.support.c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Support us on Ko-fi");
            Cup({at.x + S(12), at.y + S(10)});
        }

        hover.clear();
        ImGui::SetCursorScreenPos({o.x + S(SideWidth), o.y});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
        ImGui::BeginChild("page", {S(w - SideWidth), S(h - FooterHeight)}, 0, 0);
        ImGui::PushID(page);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (page == 0) Home(at, w - SideWidth);
        else Settings(game.pages[size_t(page - 1)], at, w - SideWidth);
        ImGui::PopID();
        ImGui::EndChild();
        ImGui::PopStyleColor();

        const float fy = o.y + S(h - 57), fx = o.x + S(SideWidth + 36);
        if (Button("reset", "Reset this page", {fx, fy}, {124, 38}, Field)) ResetPage();
        if (Button("save", "Save settings", {fx + S(140), fy}, {116, 38}, Field)) Save();
        const bool footerPlay = page != 0;
        if (footerPlay && Button("footerplay", "PLAY", {o.x + S(w - 36 - 166), fy}, {166, 38}, Accent, Text, game.Problem(folder).empty(), heading, 15)) Play();
        const float right = footerPlay ? 186 : 0;
        const bool offer = updateState == Update::Found;
        if (offer && Button("update", "UPDATE TO " + update->version, {o.x + S(w - 36 - right - 150), fy}, {150, 38}, Field)) StartUpdate();
        const float room = w - SideWidth - 36 - 276 - 36 - right - (offer ? 170 : 0);
        const std::string& shown = hover.empty() ? status : hover;
        const float th = Size(body, 12, shown, room).y;
        Put(body, 12, {fx + S(276), fy + (S(38) - th) / 2}, hover.empty() && statusProblem ? Warn : Muted, shown, room);
        AskSave();
        ImGui::End();
    }

    void AskSave() {
        if (askSave) { ImGui::OpenPopup("Unsaved changes"); askSave = false; }
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), 0, {0.5f, 0.5f});
        if (!ImGui::BeginPopupModal("Unsaved changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) return;
        ImGui::PushFont(body, 14);
        ImGui::TextUnformatted("Save the changed settings?");
        ImGui::Dummy({0, S(6)});
        if (ImGui::Button("Save", {S(90), S(32)}) && Save()) quit = true;
        ImGui::SameLine();
        if (ImGui::Button("Discard", {S(90), S(32)})) quit = true;
        ImGui::SameLine();
        if (ImGui::Button("Cancel", {S(90), S(32)}) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        ImGui::PopFont();
        ImGui::EndPopup();
    }
    void Close() { if (dirty && child == 0) askSave = true; else quit = true; }

    // ---- update ----------------------------------------------------------------------------------------------

    void StartCheck() {
        if (const Setting* s = game.Find("updates"); s && s->selected == 0) return;
        updateState = Update::Checking;
        updating = std::thread([this] { update = updater::Check(game); updateDone = true; });
    }
    void StartUpdate() {
        const std::string target = updater::AppImage();
        if (target.empty() || update->url.empty()) { SDL_OpenURL(("https://github.com/" + game.repository + "/releases/latest").c_str()); return; }
        if (dirty && !Save()) return;
        updateState = Update::Installing;
        updatePercent = 0;
        updating = std::thread([this, target] { updateError = updater::Install(*update, target, updatePercent); updateDone = true; });
    }
    void WatchUpdate() {
        if (!updateDone.exchange(false)) return;
        updating.join();
        if (updateState == Update::Checking) {
            updateState = update ? Update::Found : Update::None;
            if (update) Say("Version " + update->version + " is available.");
        } else if (updateError.empty()) {
            updateState = Update::Installed;
            quit = true;
        } else {
            updateState = Update::Found;
            Say("The update did not work: " + updateError, true);
        }
    }

    // ---- start -----------------------------------------------------------------------------------------------

    void Play() {
        const std::string problem = game.Problem(folder);
        if (!problem.empty()) { page = 0; Say(problem, true); return; }
        if (!Save()) return;
        const char* given = std::getenv("LAUNCHER_START");
        const std::string program = given ? given : (game.root / game.start).string();
        std::error_code ec;
        fs::create_directories(game.root / "logs", ec);
        const std::string log = (game.root / "logs" / "last-run.log").string();
        std::vector<char*> arguments{const_cast<char*>(program.c_str())};
        for (auto& a : game.arguments) arguments.push_back(a.data());
        arguments.push_back(nullptr);
        const pid_t pid = fork();
        if (pid < 0) { Say("The game could not be started.", true); return; }
        if (pid == 0) {
            setsid();
            if (chdir(game.root.c_str()) != 0) _exit(126);
            const int out = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out >= 0) { dup2(out, 1); dup2(out, 2); close(out); }
            execv(program.c_str(), arguments.data());
            _exit(127);
        }
        child = pid;
        started = SDL_GetTicks();
    }

    // The launcher stays until the game has run for a while: only then is it known that it started.
    void WatchGame() {
        if (child == 0) return;
        int state = 0;
        if (waitpid(child, &state, WNOHANG) == child) {
            child = 0;
            const int code = WIFEXITED(state) ? WEXITSTATUS(state) : 128 + WTERMSIG(state);
            Say(code == 0 ? "The game closed." : code == 127 ? "The game program was not found." : "The game closed while starting (code " + std::to_string(code) + "). See logs/last-run.log.", code != 0);
            SDL_ShowWindow(window);
        } else if (SDL_GetTicks() - started > 15000) {
            quit = true;
        }
    }

    void Loading(ImVec2 o, float w, float h) {
        auto* draw = ImGui::GetWindowDrawList();
        DrawArt("play", o, {o.x + S(w), o.y + S(h)});
        const bool installs = updateState == Update::Installing;
        std::string title = installs ? "UPDATING TO " + update->version : "STARTING " + game.name;
        for (char& c : title) c = char(std::toupper(static_cast<unsigned char>(c)));
        Put(heading, 34, {o.x + S(58), o.y + S(h - 150)}, Text, title);
        Put(body, 16, {o.x + S(58), o.y + S(h - 98)}, Text, installs ? "Downloading... " + std::to_string(updatePercent.load()) + " %" : "The first start prepares the game files and can take a few minutes.");
        const float y = o.y + S(h - 60), from = o.x + S(58), length = S(w - 116), t = std::fmod(float(SDL_GetTicks()) / 1600, 1.0f) * 1.3f - 0.3f;
        draw->AddRectFilled({from, y}, {from + length, y + S(3)}, IM_COL32(0x2A, 0x2A, 0x2E, 255));
        const float a = installs ? 0 : std::max(t, 0.0f), b = installs ? float(updatePercent.load()) / 100 : std::min(t + 0.3f, 1.0f);
        draw->AddRectFilled({from + length * a, y}, {from + length * b, y + S(3)}, Accent);
    }

    // ---- window ----------------------------------------------------------------------------------------------

    void Style(float scale) const {
        ImGuiStyle& s = ImGui::GetStyle();
        s = ImGuiStyle();
        s.FontScaleDpi = scale;
        s.WindowBorderSize = 0;
        s.PopupBorderSize = 1;
        s.ScrollbarSize = 10;
        const auto color = [](ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); };
        s.Colors[ImGuiCol_WindowBg] = color(IM_COL32(0x11, 0x11, 0x14, 255));
        s.Colors[ImGuiCol_PopupBg] = color(IM_COL32(0x1A, 0x1A, 0x1E, 252));
        s.Colors[ImGuiCol_Border] = color(Edge);
        s.Colors[ImGuiCol_Text] = color(Text);
        s.Colors[ImGuiCol_Header] = s.Colors[ImGuiCol_HeaderActive] = s.Colors[ImGuiCol_ButtonActive] = color(Accent);
        s.Colors[ImGuiCol_HeaderHovered] = s.Colors[ImGuiCol_ButtonHovered] = color(FieldHover);
        s.Colors[ImGuiCol_Button] = color(Field);
        s.Colors[ImGuiCol_TitleBgActive] = color(Side);
        s.Colors[ImGuiCol_ScrollbarBg] = {0, 0, 0, 0};
        s.Colors[ImGuiCol_ScrollbarGrab] = s.Colors[ImGuiCol_ScrollbarGrabHovered] = s.Colors[ImGuiCol_ScrollbarGrabActive] = color(IM_COL32(0x55, 0x55, 0x5C, 255));
        s.Colors[ImGuiCol_ModalWindowDimBg] = {0, 0, 0, 0.6f};
        s.Colors[ImGuiCol_NavCursor] = color(Text);
        s.ScaleAllSizes(scale);
    }

    void Draw() {
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        Frame();
        ImGui::Render();
        // macOS counts in points: on a Retina display one is two pixels. Elsewhere this is 1.
        SDL_SetRenderScale(renderer, ImGui::GetIO().DisplayFramebufferScale.x, ImGui::GetIO().DisplayFramebufferScale.y);
        SDL_SetRenderDrawColor(renderer, 0x11, 0x11, 0x14, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
    }

    int Run(bool play, const std::string& shots) {
        if (!SDL_Init(SDL_INIT_VIDEO)) { std::fprintf(stderr, "launcher: %s\n", SDL_GetError()); return 1; }
        const float scale = std::max(1.0f, SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()));
        window = SDL_CreateWindow((game.name + " Launcher").c_str(), int(1282 * scale), int(862 * scale), SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
        renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
        if (!renderer) { std::fprintf(stderr, "launcher: %s\n", SDL_GetError()); return 1; }
        SDL_SetWindowMinimumSize(window, int(960 * scale), int(600 * scale));
        SDL_SetRenderVSync(renderer, 1);
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        const auto font = [&](const char* name) {
            const std::string file = (game.data / "fonts" / name).string();
            ImFont* f = fs::exists(file) ? io.Fonts->AddFontFromFileTTF(file.c_str(), 16) : nullptr;
            return f ? f : io.Fonts->AddFontDefault();
        };
        body = font("Barlow-Regular.ttf");
        heading = font("Barlow-SemiBold.ttf");
        Style(scale);
        ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
        ImGui_ImplSDLRenderer3_Init(renderer);
        if (play) Play();
        else if (shots.empty()) StartCheck();
        for (int shot = 0; !shots.empty() && shot <= int(game.pages.size()); ++shot) {
            page = shot;
            Draw();
            Draw();
            if (SDL_Surface* picture = SDL_RenderReadPixels(renderer, nullptr)) {
                SDL_SaveBMP(picture, (shots + "/page" + std::to_string(shot) + ".bmp").c_str());
                SDL_DestroySurface(picture);
            }
            quit = true;
        }
        while (!quit) {
            SDL_Event e;
            // Redrawn on input, and steadily only while the game starts.
            if (SDL_WaitEventTimeout(&e, child != 0 || updateState == Update::Installing ? 30 : 250)) {
                do {
                    if (e.type == SDL_EVENT_QUIT && updateState != Update::Installing) Close();
                    if (!CaptureEvent(e)) ImGui_ImplSDL3_ProcessEvent(&e);
                } while (SDL_PollEvent(&e));
            }
            WatchGame();
            WatchUpdate();
            Draw();
            SDL_RenderPresent(renderer);
        }
        if (updating.joinable()) updating.join();
        for (auto& [name, p] : pictures) SDL_DestroyTexture(p.texture);
        ImGui_ImplSDLRenderer3_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        if (updateState == Update::Installed) {
            const std::string target = updater::AppImage();
            unsetenv("LD_LIBRARY_PATH");
            execl(target.c_str(), target.c_str(), nullptr);
        }
        return 0;
    }
};

}  // namespace

int main(int argc, char** argv) {
    bool play = false, check = false;
    std::string shots;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        play |= a == "--play";
        check |= a == "--check";
        if (a == "--shots" && i + 1 < argc) shots = argv[++i];
    }
    const auto folder = [](const char* name, fs::path fallback) { const char* v = std::getenv(name); return fs::absolute(v && *v ? fs::path(v) : fallback); };
    try {
        Launcher launcher;
        const fs::path root = folder("LAUNCHER_ROOT", fs::current_path());
        launcher.game = Game::Load(root, folder("LAUNCHER_DATA", root / "launcher"));
        launcher.folder = launcher.game.Folder();
        launcher.game.Read();
        if (check) {
            launcher.game.Save();
            std::printf("%s: %zu pages, folder '%s' %s\n", launcher.game.name.c_str(), launcher.game.pages.size(), launcher.folder.c_str(), launcher.game.Problem(launcher.folder).c_str());
            return 0;
        }
        return launcher.Run(play, shots);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "launcher: %s\n", e.what());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Launcher", e.what(), nullptr);
        return 1;
    }
}
