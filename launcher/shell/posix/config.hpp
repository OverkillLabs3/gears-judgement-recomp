// launcher.json and the settings file, for the Linux and macOS launcher. The rules are those of
// GameConfig.cs: only changed settings are written, and every other line of the file stays as it is.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---- JSON: just what launcher.json needs ----------------------------------------------------------------

struct Json {
    enum Kind { Null, Bool, Number, String, Array, Object } kind = Null;
    bool boolean = false;
    double number = 0;
    std::string text;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> members;

    // Defined below: inside, the pair in members is not complete yet, which clang does not accept.
    Json();
    ~Json();
    Json(const Json&);
    Json(Json&&) noexcept;
    Json& operator=(const Json&);
    Json& operator=(Json&&) noexcept;

    const Json& operator[](const char* name) const {
        static const Json none;
        for (const auto& [key, value] : members) if (key == name) return value;
        return none;
    }
    std::string Text(const char* fallback = "") const { return kind == String ? text : fallback; }
    double Num(double fallback = 0) const { return kind == Number ? number : fallback; }
    std::vector<std::string> List() const {
        std::vector<std::string> out;
        for (const auto& item : items) out.push_back(item.text);
        return out;
    }
    static Json Parse(const std::string& source) {
        size_t at = 0;
        Json value = Value(source, at, 0);
        Space(source, at);
        if (at != source.size()) Bad(at);
        return value;
    }

private:
    [[noreturn]] static void Bad(size_t at) { throw std::runtime_error("launcher.json is damaged near character " + std::to_string(at)); }
    static void Space(const std::string& s, size_t& at) { while (at < s.size() && std::string_view(" \t\r\n").find(s[at]) != std::string_view::npos) ++at; }
    static void Expect(const std::string& s, size_t& at, std::string_view word) {
        if (s.compare(at, word.size(), word) != 0) Bad(at);
        at += word.size();
    }
    static std::string Quoted(const std::string& s, size_t& at) {
        Expect(s, at, "\"");
        std::string out;
        while (at < s.size() && s[at] != '"') {
            if (s[at] != '\\') { out += s[at++]; continue; }
            if (++at >= s.size()) break;
            const char c = s[at++];
            if (c == 'u') {
                if (at + 4 > s.size()) Bad(at);
                const unsigned code = unsigned(std::strtoul(s.substr(at, 4).c_str(), nullptr, 16));
                at += 4;
                if (code < 0x80) out += char(code);
                else if (code < 0x800) { out += char(0xC0 | code >> 6); out += char(0x80 | (code & 63)); }
                else { out += char(0xE0 | code >> 12); out += char(0x80 | (code >> 6 & 63)); out += char(0x80 | (code & 63)); }
            } else {
                out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
            }
        }
        Expect(s, at, "\"");
        return out;
    }
    static Json Value(const std::string& s, size_t& at, int depth) {
        Space(s, at);
        if (at >= s.size() || depth > 32) Bad(at);
        Json v;
        if (s[at] == '{' || s[at] == '[') {
            const bool object = s[at++] == '{';
            const char close = object ? '}' : ']';
            v.kind = object ? Object : Array;
            for (Space(s, at); at < s.size() && s[at] != close; Space(s, at)) {
                if (object) {
                    std::string key = Quoted(s, at);
                    Space(s, at);
                    Expect(s, at, ":");
                    v.members.emplace_back(std::move(key), Value(s, at, depth + 1));
                } else {
                    v.items.push_back(Value(s, at, depth + 1));
                }
                Space(s, at);
                if (at < s.size() && s[at] == ',') ++at;
                else if (at >= s.size() || s[at] != close) Bad(at);
            }
            if (at >= s.size()) Bad(at);
            ++at;
        } else if (s[at] == '"') {
            v.kind = String;
            v.text = Quoted(s, at);
        } else if (s[at] == 't' || s[at] == 'f') {
            v.kind = Bool;
            v.boolean = s[at] == 't';
            Expect(s, at, v.boolean ? "true" : "false");
        } else if (s[at] == 'n') {
            Expect(s, at, "null");
        } else {
            char* end = nullptr;
            v.kind = Number;
            v.number = std::strtod(s.c_str() + at, &end);
            if (end == s.c_str() + at) Bad(at);
            at = size_t(end - s.c_str());
        }
        return v;
    }
};
inline Json::Json() = default;
inline Json::~Json() = default;
inline Json::Json(const Json&) = default;
inline Json::Json(Json&&) noexcept = default;
inline Json& Json::operator=(const Json&) = default;
inline Json& Json::operator=(Json&&) noexcept = default;

// ---- the settings file ------------------------------------------------------------------------------------

inline std::string Trim(std::string s) {
    const auto from = s.find_first_not_of(" \t\r\n"), to = s.find_last_not_of(" \t\r\n");
    return from == std::string::npos ? "" : s.substr(from, to - from + 1);
}

inline std::string ReadAll(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// A flat .toml ("key = value") or an .ini ("section.key").
class SettingsFile {
public:
    SettingsFile(fs::path file, const fs::path& defaults) : path(std::move(file)), ini(path.extension() == ".ini") {
        std::error_code ec;
        const fs::path source = fs::is_regular_file(path, ec) ? path : defaults;
        if (!fs::is_regular_file(source, ec)) return;
        std::string text = ReadAll(source);
        if (text.find("\r\n") != std::string::npos) lineEnd = "\r\n";
        text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
        while (!text.empty() && text.back() == '\n') text.pop_back();
        for (size_t at = 0; at <= text.size();) {
            const size_t end = std::min(text.find('\n', at), text.size());
            lines.push_back(text.substr(at, end - at));
            at = end + 1;
        }
    }

    std::optional<std::string> Get(const std::string& key) const {
        int end = -1;
        const int at = Find(key, end);
        if (at < 0) return std::nullopt;
        std::string value = Trim(lines[size_t(at)].substr(lines[size_t(at)].find('=') + 1));
        // toml: drop a comment behind the value, but not a # inside quotes
        if (!ini && !value.empty() && value[0] != '"') value = Trim(value.substr(0, value.find('#')));
        return value;
    }

    void Set(const std::string& key, const std::optional<std::string>& value) {
        int end = -1;
        const int at = Find(key, end);
        if (!value) {
            if (at >= 0) lines.erase(lines.begin() + at);
            return;
        }
        const auto dot = key.find('.');
        const std::string line = ini ? key.substr(dot + 1) + "=" + *value : key + " = " + *value;
        if (at >= 0 && !InManagedBlock(size_t(at))) { lines[size_t(at)] = line; return; }
        if (!ini) { lines.insert(lines.begin(), line); return; }
        if (end < 0) {
            if (!lines.empty()) lines.push_back("");
            lines.push_back("[" + key.substr(0, dot) + "]");
            end = int(lines.size());
        }
        lines.insert(lines.begin() + end, line);
    }

    // Throws when the file cannot be written.
    void Save() const {
        if (path.has_parent_path()) fs::create_directories(path.parent_path());
        const fs::path temporary = path.string() + ".tmp";
        {
            std::ofstream out(temporary, std::ios::binary);
            for (const auto& line : lines) out << line << lineEnd;
            out.flush();
            if (!out) throw std::runtime_error("cannot write " + temporary.string());
        }
        fs::rename(temporary, path);
    }

private:
    // The game rewrites what is between "# >>>" and "# <<<" at every start. A choice made here belongs above it, where the
    // game leaves it alone.
    bool InManagedBlock(size_t at) const {
        bool inside = false;
        for (size_t i = 0; i < at; ++i) {
            if (lines[i].rfind("# >>>", 0) == 0) inside = true;
            else if (lines[i].rfind("# <<<", 0) == 0) inside = false;
        }
        return inside;
    }

    int Find(const std::string& key, int& sectionEnd) const {
        const auto dot = key.find('.');
        const std::string wanted = ini ? key.substr(0, dot) : "", name = ini ? key.substr(dot + 1) : key;
        std::string section;
        sectionEnd = -1;
        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string line = Trim(lines[i]);
            if (line.size() > 2 && line.front() == '[' && line.back() == ']') {
                section = line.substr(1, line.size() - 2);
                if (section == wanted) sectionEnd = int(i) + 1;
                continue;
            }
            if (section != wanted) continue;
            if (!line.empty()) sectionEnd = int(i) + 1;
            const auto equals = line.find('=');
            if (equals != std::string::npos && Trim(line.substr(0, equals)) == name) return int(i);
        }
        return -1;
    }

    fs::path path;
    bool ini;
    std::vector<std::string> lines;
    std::string lineEnd = "\n";
};

// ---- launcher.json -----------------------------------------------------------------------------------------

struct Option {
    std::string text;
    std::vector<std::pair<std::string, std::optional<std::string>>> set;  // no value removes the key
};

struct Setting {
    std::string id, label, hint, kind, key, defaultText, unit, format;
    std::vector<Option> options;
    double fallback = 0, minimum = 0, maximum = 100, step = 1, scale = 1;

    int selected = 0;  // choice and toggle; -1 is a value of the player's own that no option knows
    double value = 0;  // slider
    std::vector<std::string> keys;

    explicit Setting(const Json& j)
        : id(j["Id"].Text()), label(j["Label"].Text()), hint(j["Hint"].Text()), kind(j["Kind"].Text("choice")), key(j["Key"].Text()),
          defaultText(j["DefaultText"].Text()), unit(j["Unit"].Text()), format(j["Format"].Text("0.####")), fallback(j["Default"].Num()),
          minimum(j["Minimum"].Num()), maximum(j["Maximum"].Num(100)), step(j["Step"].Num(1)), scale(j["Scale"].Num(1)) {
        for (const auto& o : j["Options"].items) {
            Option option{o["Text"].Text(), {}};
            for (const auto& [name, v] : o["Set"].members) option.set.emplace_back(name, v.kind == Json::String ? std::optional(v.text) : std::nullopt);
            options.push_back(std::move(option));
        }
    }

    void Reset() {
        selected = int(fallback);
        value = fallback;
        keys = Split(defaultText);
    }

    void Read(const SettingsFile& file) {
        Reset();
        if (kind == "keys") {
            if (auto text = file.Get(key)) {
                text->erase(std::remove(text->begin(), text->end(), '"'), text->end());
                keys = Split(*text);
            }
        } else if (kind == "slider") {
            if (const auto text = file.Get(key)) {
                char* end = nullptr;
                const double stored = std::strtod(text->c_str(), &end);
                // Outside the range is a special value, such as 0 for "the game's own": show the default.
                const double shown = std::round(stored / scale / step) * step;
                if (end != text->c_str() && shown >= minimum && shown <= maximum) value = shown;
            }
        } else {
            int written = -1;
            bool present = false;
            selected = -1;
            for (size_t i = 0; i < options.size(); ++i) {
                int count = 0;
                bool all = true;
                for (const auto& [name, wanted] : options[i].set) {
                    const auto stored = file.Get(name);
                    present |= stored.has_value();
                    count += wanted.has_value();
                    all &= stored == wanted;
                }
                if (all && count > written) { written = count; selected = int(i); }
            }
            if (selected < 0 && !present) selected = int(fallback);
        }
        saved = State();
    }

    // Only what was changed is written, so the file keeps everything else as the player left it.
    void Write(SettingsFile& file) {
        if (State() == saved) return;
        saved = State();
        if (kind == "keys") {
            const std::string text = Join(keys);
            file.Set(key, text == defaultText ? std::nullopt : std::optional("\"" + text + "\""));
        } else if (kind == "slider") {
            file.Set(key, value == fallback ? std::nullopt : std::optional(Number(value * scale)));
        } else if (selected >= 0) {
            for (const auto& [name, v] : options[size_t(selected)].set) file.Set(name, v);
        }
    }

    // "0.####": at most that many decimals, without trailing zeros.
    std::string Number(double v) const {
        const auto dot = format.find('.');
        char text[64];
        std::snprintf(text, sizeof(text), "%.*f", dot == std::string::npos ? 0 : int(format.size() - dot - 1), v);
        std::string s = text;
        if (s.find('.') != std::string::npos) {
            while (s.back() == '0') s.pop_back();
            if (s.back() == '.') s.pop_back();
        }
        return s == "-0" ? "0" : s;
    }

    static std::vector<std::string> Split(const std::string& text) {
        std::vector<std::string> out;
        for (size_t at = 0; at <= text.size();) {
            const size_t end = std::min(text.find(',', at), text.size());
            if (std::string part = Trim(text.substr(at, end - at)); !part.empty()) out.push_back(std::move(part));
            at = end + 1;
        }
        return out;
    }
    static std::string Join(const std::vector<std::string>& parts, const char* with = ",") {
        std::string out;
        for (const auto& p : parts) out += (out.empty() ? "" : with) + p;
        return out;
    }

private:
    std::string State() const { return std::to_string(selected) + "|" + Number(value) + "|" + Join(keys); }
    std::string saved;
};

struct Card {
    std::string title, note;
    std::vector<Setting> settings;
};
struct Page {
    std::string name, hint, background;
    std::vector<Card> cards;
};

struct Game {
    std::string name, tagline, version, renderer, repository, support, settings, defaults, start;
    std::vector<std::string> logo, arguments, quick;
    std::string filesLabel, pathFile, filesHelp;
    std::vector<std::string> required;
    std::vector<Page> pages;
    fs::path root;  // settings, saves and logs live here
    fs::path data;  // launcher.json and the pictures

    // A path in launcher.json may be written with Windows separators.
    static std::string Local(std::string path) { std::replace(path.begin(), path.end(), '\\', '/'); return path; }

    static Game Load(const fs::path& root, const fs::path& data) {
        const std::string text = ReadAll(data / "launcher.json");
        if (text.empty()) throw std::runtime_error("launcher.json was not found in " + data.string());
        const Json j = Json::Parse(text);
        Game g;
        g.root = root;
        g.data = data;
        g.name = j["Name"].Text();
        g.logo = j["Logo"].List();
        g.tagline = j["Tagline"].Text();
        g.version = j["Version"].Text();
        g.renderer = j["PosixRenderer"].Text(j["Renderer"].Text().c_str());
        g.repository = j["Repository"].Text();
        g.support = j["Support"].Text();
        g.settings = Local(j["Settings"].Text());
        g.defaults = Local(j["Defaults"].Text());
        g.start = Local(j["PosixStart"].Text());
        g.arguments = j["PosixArguments"].List();
        g.quick = j["Quick"].List();
        const Json& files = j["Files"];
        const Json& posix = j["PosixFiles"].kind == Json::Object ? j["PosixFiles"] : files;
        g.filesLabel = posix["Label"].Text("Game folder");
        g.pathFile = Local(posix["PathFile"].Text());
        g.filesHelp = posix["Help"].Text();
        for (const auto& r : posix["Required"].items) g.required.push_back(Local(r.text));
        for (const auto& p : j["Pages"].items) {
            Page page{p["Name"].Text(), p["Hint"].Text(), p["Background"].Text(), {}};
            for (const auto& c : p["Cards"].items) {
                Card card{c["Title"].Text(), (c["PosixNote"].kind == Json::String ? c["PosixNote"] : c["Note"]).Text(), {}};
                for (const auto& s : c["Settings"].items) if (s["WindowsOnly"].kind != Json::Bool) card.settings.emplace_back(s);
                if (!card.settings.empty()) page.cards.push_back(std::move(card));
            }
            if (!page.cards.empty()) g.pages.push_back(std::move(page));
        }
        g.quick.erase(std::remove_if(g.quick.begin(), g.quick.end(), [&](const std::string& id) { return g.Find(id) == nullptr; }), g.quick.end());
        return g;
    }

    Setting* Find(const std::string& id) {
        Setting* found = nullptr;
        ForEach([&](Setting& s) { if (s.id == id) found = &s; });
        return found;
    }
    template <typename F> void ForEach(F f) { for (auto& p : pages) for (auto& c : p.cards) for (auto& s : c.settings) f(s); }

    SettingsFile Open() const { return {root / settings, defaults.empty() ? fs::path() : fs::exists(root / defaults) ? root / defaults : data / fs::path(defaults).filename()}; }
    void Read() { const auto file = Open(); ForEach([&](Setting& s) { s.Read(file); }); }
    void Save() { auto file = Open(); ForEach([&](Setting& s) { s.Write(file); }); file.Save(); }

    std::string Folder() const {
        if (pathFile.empty()) return root.string();
        std::ifstream in(root / pathFile);
        std::string line;
        std::getline(in, line);
        return Trim(line);
    }
    std::string Problem(const std::string& folder) const {
        if (folder.empty()) return "Choose the folder with your own game files.";
        std::string missing;
        for (const auto& r : required) {
            bool found = false;
            for (size_t at = 0; at <= r.size() && !found;) {
                const size_t end = std::min(r.find('|', at), r.size());
                std::error_code ec;
                found = fs::exists(fs::path(folder) / r.substr(at, end - at), ec);
                at = end + 1;
            }
            if (!found) missing += (missing.empty() ? "" : ", ") + r.substr(0, r.find('|'));
        }
        return missing.empty() ? "" : "Not found in this folder: " + missing;
    }
};
