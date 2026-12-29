using System.IO;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.RegularExpressions;

namespace GameLauncher;

// launcher.json describes one game: its name, pages, settings and how to start it. The window is the
// same for every game.
public sealed class GameConfig
{
    public string Name { get; set; } = "";
    public string[] Logo { get; set; } = [];            // big title lines
    public string Tagline { get; set; } = "";
    public string Version { get; set; } = "";
    public string Renderer { get; set; } = "";
    public string Repository { get; set; } = "";
    public string Support { get; set; } = "";           // address behind the cup in the corner
    public string Settings { get; set; } = "";          // file the settings live in
    public string Defaults { get; set; } = "";          // copied to Settings when that does not exist yet
    public string Start { get; set; } = "";
    public string[] Arguments { get; set; } = [];
    public string[] Processes { get; set; } = [];       // whose window ends the loading screen
    public GameFiles Files { get; set; } = new();
    public string[] Quick { get; set; } = [];           // setting ids shown on Play
    public List<Page> Pages { get; set; } = [];

    [JsonIgnore] public string Root { get; private set; } = "";
    [JsonIgnore] public IEnumerable<Setting> AllSettings => Pages.SelectMany(p => p.Cards).SelectMany(c => c.Settings);

    public static GameConfig Load(string root)
    {
        var options = new JsonSerializerOptions { PropertyNameCaseInsensitive = true, ReadCommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true };
        var config = JsonSerializer.Deserialize<GameConfig>(File.ReadAllText(Path.Combine(root, "launcher", "launcher.json")), options)
            ?? throw new InvalidDataException("launcher.json is empty.");
        config.Root = root;
        return config;
    }

    public string InRoot(string relative) => Path.Combine(Root, relative);

    // "id=0,2": the setting has one of these options selected. Several conditions are separated by ";".
    public bool Holds(string condition) => condition.Length == 0 || condition.Split(';').All(part =>
    {
        var sides = part.Split('=');
        return sides[1].Split(',').Contains(AllSettings.Single(s => s.Id == sides[0]).Selected.ToString());
    });
    public bool Shown(Setting s) => Holds(s.Show);
    public bool Locked(Setting s) => s.Needs.Length != 0 && !File.Exists(InRoot(s.Needs));
    // The rows change with it.
    public bool Decides(Setting s) => AllSettings.Any(o => (o.Show + ";" + o.Upscaled?.When).Split(';').Any(part => part.StartsWith(s.Id + "=")));
}

public sealed class GameFiles
{
    public string Label { get; set; } = "Game folder";
    public string[] Required { get; set; } = [];        // relative to the game folder; "a|b" means either
    public string PathFile { get; set; } = "";          // text file that remembers the folder; empty = beside the launcher
    public string Help { get; set; } = "";

    public string Folder(GameConfig game)
    {
        if (PathFile.Length == 0) return game.Root.TrimEnd('\\');
        var file = game.InRoot(PathFile);
        return File.Exists(file) ? (File.ReadLines(file).FirstOrDefault() ?? "").Trim() : "";
    }

    public string Problem(string folder)
    {
        if (folder.Length == 0) return "Choose the folder with your own game files.";
        var missing = Required.Where(r => !r.Split('|').Any(p => Path.Exists(Path.Combine(folder, p)))).Select(r => r.Split('|')[0]).ToArray();
        return missing.Length == 0 ? "" : "Not found in this folder: " + string.Join(", ", missing);
    }
}

public sealed class Page
{
    public string Name { get; set; } = "";
    public string Hint { get; set; } = "";
    public string Background { get; set; } = "";
    public List<Card> Cards { get; set; } = [];
}

public sealed class Card
{
    public string Title { get; set; } = "";
    public string Note { get; set; } = "";
    public List<Setting> Settings { get; set; } = [];
}

public sealed class Setting
{
    public string Id { get; set; } = "";
    public string Label { get; set; } = "";
    public string Hint { get; set; } = "";
    public string Details { get; set; } = "";
    public string Kind { get; set; } = "choice";        // choice, toggle, slider, keys
    public List<Option> Options { get; set; } = [];     // toggle: off, then on
    public double Default { get; set; }                 // option index, or the slider's value
    public string Key { get; set; } = "";               // slider, keys
    public string DefaultText { get; set; } = "";       // keys: comma-separated engine key names
    public double Minimum { get; set; }
    public double Maximum { get; set; } = 100;
    public double Step { get; set; } = 1;
    public double Scale { get; set; } = 1;              // file value = shown value * Scale
    public string Format { get; set; } = "0.####";
    public string Unit { get; set; } = "";
    public string Show { get; set; } = "";              // condition, see GameConfig.Holds: hidden while it does not hold
    public string Needs { get; set; } = "";             // file next to the launcher: without it the row is locked
    public Upscaled? Upscaled { get; set; }             // render resolution: how it reads while an upscaler starts from it

    [JsonIgnore] public int Selected { get; set; }      // choice, toggle
    [JsonIgnore] public double Value { get; set; }      // slider
    [JsonIgnore] public List<string> Keys { get; private set; } = [];

    public void Reset() { Selected = (int)Default; Value = Default; Keys = Split(DefaultText); }
    private static List<string> Split(string text) => [.. text.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries)];

    private string saved = "";
    private string State => $"{Selected}|{Value}|{string.Join(',', Keys)}";

    public void Read(SettingsFile file) { ReadValue(file); saved = State; }
    // Only what was changed is written, so the file keeps everything else as the player left it.
    public void Write(SettingsFile file) { if (State != saved) WriteValue(file); saved = State; }

    private void ReadValue(SettingsFile file)
    {
        Reset();
        if (Kind == "keys")
        {
            if (file.Get(Key) is { } text) Keys = Split(text.Trim('"'));
            return;
        }
        if (Kind == "slider")
        {
            if (double.TryParse(file.Get(Key), System.Globalization.CultureInfo.InvariantCulture, out var stored))
            {
                // Outside the range is a special value, such as 0 for "the game's own": show the default.
                double shown = Math.Round(stored / Scale / Step) * Step;
                if (shown >= Minimum && shown <= Maximum) Value = shown;
            }
            return;
        }
        // The most specific option whose every key has its value wins. A value no option knows is the
        // player's own: it is shown as custom (-1) and never overwritten.
        int written = -1;
        bool present = false;
        Selected = -1;
        for (int i = 0; i < Options.Count; ++i)
        {
            var set = Options[i].Set;
            present |= set.Keys.Any(k => file.Get(k) != null);
            int count = set.Count(p => p.Value != null);
            if (count > written && set.All(p => file.Get(p.Key) == p.Value)) { written = count; Selected = i; }
        }
        if (Selected < 0 && !present) Selected = (int)Default;
    }

    private void WriteValue(SettingsFile file)
    {
        if (Kind == "keys") { var text = string.Join(",", Keys); file.Set(Key, text == DefaultText ? null : "\"" + text + "\""); }
        else if (Kind == "slider") file.Set(Key, Value == Default ? null : (Value * Scale).ToString(Format, System.Globalization.CultureInfo.InvariantCulture));
        else if (Selected >= 0) foreach (var (key, value) in Options[Selected].Set) file.Set(key, value);
    }
}

public sealed class Upscaled
{
    public string When { get; set; } = "";
    public string Label { get; set; } = "";
    public string Hint { get; set; } = "";
}

public sealed class Option
{
    public int Height { get; set; }                     // render resolution: lines the game draws
    public string Text { get; set; } = "";
    public Dictionary<string, string?> Set { get; set; } = [];   // null removes the key
    public Dictionary<string, int> Also { get; set; } = [];      // picking this option also picks these: setting id, option index
}

// A flat .toml ("key = value") or an .ini ("section.key"). Every other line, comments included, stays as it is.
public sealed partial class SettingsFile
{
    private readonly string path;
    private readonly bool ini;
    private readonly List<string> lines;
    private readonly string lineEnd = "\r\n";

    public SettingsFile(string path, string defaults)
    {
        this.path = path;
        ini = path.EndsWith(".ini", StringComparison.OrdinalIgnoreCase);
        var source = File.Exists(path) ? path : defaults;
        if (!File.Exists(source)) { lines = []; return; }
        var text = File.ReadAllText(source);
        if (text.Contains('\n') && !text.Contains("\r\n")) lineEnd = "\n";
        lines = [.. text.ReplaceLineEndings("\n").TrimEnd('\n').Split('\n')];
    }

    [GeneratedRegex(@"^\s*([A-Za-z0-9_\-]+)\s*=\s*(.*?)\s*$")] private static partial Regex Pair();
    [GeneratedRegex(@"^\s*\[(.+?)\]\s*$")] private static partial Regex Header();

    private int Find(string key, out int sectionEnd)
    {
        string wanted = ini ? key[..key.IndexOf('.')] : "", name = ini ? key[(key.IndexOf('.') + 1)..] : key, section = "";
        sectionEnd = -1;
        for (int i = 0; i < lines.Count; ++i)
        {
            if (Header().Match(lines[i]) is { Success: true } header) { section = header.Groups[1].Value; if (section == wanted) sectionEnd = i + 1; continue; }
            if (section != wanted) continue;
            if (lines[i].Trim().Length != 0) sectionEnd = i + 1;
            if (Pair().Match(lines[i]) is { Success: true } pair && pair.Groups[1].Value == name) return i;
        }
        return -1;
    }

    public string? Get(string key)
    {
        int at = Find(key, out _);
        if (at < 0) return null;
        var value = Pair().Match(lines[at]).Groups[2].Value;
        // toml: drop a comment behind the value, but not a # inside quotes
        if (!ini && value.Length != 0 && value[0] != '"' && value.IndexOf('#') is >= 0 and var hash) value = value[..hash].TrimEnd();
        return value;
    }

    public void Set(string key, string? value)
    {
        int at = Find(key, out int end);
        if (value == null) { if (at >= 0) lines.RemoveAt(at); return; }
        var line = ini ? key[(key.IndexOf('.') + 1)..] + "=" + value : key + " = " + value;
        if (at >= 0 && !InManagedBlock(at)) { lines[at] = line; return; }
        if (!ini) { lines.Insert(0, line); return; }
        if (end < 0) { if (lines.Count != 0) lines.Add(""); lines.Add("[" + key[..key.IndexOf('.')] + "]"); end = lines.Count; }
        lines.Insert(end, line);
    }

    // The game rewrites what is between "# >>>" and "# <<<" at every start. A choice made here belongs above it, where the
    // game leaves it alone.
    private bool InManagedBlock(int at)
    {
        bool inside = false;
        for (int i = 0; i < at; ++i)
        {
            if (lines[i].StartsWith("# >>>", StringComparison.Ordinal)) inside = true;
            else if (lines[i].StartsWith("# <<<", StringComparison.Ordinal)) inside = false;
        }
        return inside;
    }

    public void Save()
    {
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        var temporary = path + ".tmp";
        File.WriteAllText(temporary, string.Join(lineEnd, lines) + lineEnd);
        File.Move(temporary, path, true);
    }
}
