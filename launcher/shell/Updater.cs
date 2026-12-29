using System.IO;
using System.IO.Compression;
using System.Net.Http;
using System.Security.Cryptography;
using System.Text.Json;

namespace GameLauncher;

// Looks for a newer release on the project's Releases page and installs it over the program files. Only files the
// release holds are replaced; settings, saves and game files are not in it.
public sealed class Updater(GameConfig game, string api = "https://api.github.com", string site = "https://github.com")
{
    public sealed record Release(Version Version, string Url, string Sha256);

    private const string Staging = "update_download";
    private string Folder => game.InRoot(Staging);
    private static readonly HttpClient http = CreateClient();
    private static HttpClient CreateClient()
    {
        var client = new HttpClient { Timeout = Timeout.InfiniteTimeSpan };
        client.DefaultRequestHeaders.UserAgent.ParseAdd("GameLauncher/1.0");
        return client;
    }

    // The newest release when it is newer than this one and can be installed; null when there is none or no connection.
    public async Task<Release?> Check()
    {
        if (game.Repository.Length == 0 || !Version.TryParse(game.Version, out var installed)) return null;
        try
        {
            using var limit = new CancellationTokenSource(TimeSpan.FromSeconds(8));
            var release = Parse(await http.GetStringAsync($"{api}/repos/{game.Repository}/releases/latest", limit.Token), $"{site}/{game.Repository}/releases/download/");
            return release != null && release.Version > installed ? release : null;
        }
        catch (Exception e) when (e is HttpRequestException or OperationCanceledException or JsonException or KeyNotFoundException or InvalidOperationException) { return null; }
    }

    // Only a zip of this project's own releases counts, and only with the checksum GitHub keeps for it.
    public static Release? Parse(string json, string prefix)
    {
        using var document = JsonDocument.Parse(json);
        var tag = document.RootElement.GetProperty("tag_name").GetString() ?? "";
        if (!Version.TryParse(tag[(tag.LastIndexOf('v') + 1)..], out var version)) return null;
        foreach (var asset in document.RootElement.GetProperty("assets").EnumerateArray())
        {
            var url = asset.GetProperty("browser_download_url").GetString() ?? "";
            var digest = asset.TryGetProperty("digest", out var value) ? value.GetString() ?? "" : "";
            if (url.StartsWith(prefix, StringComparison.Ordinal) && url.EndsWith(".zip", StringComparison.OrdinalIgnoreCase) && digest.StartsWith("sha256:", StringComparison.Ordinal))
                return new Release(version, url, digest["sha256:".Length..]);
        }
        return null;
    }

    // Downloads, verifies and unpacks the release, then swaps the files in. Every replaced file is moved aside first,
    // which Windows allows for a running program too, and is put back when anything fails.
    public async Task Install(Release release, Action<double> progress, CancellationToken cancel)
    {
        CleanUp();
        Directory.CreateDirectory(Folder);
        string zip = Path.Combine(Folder, "package.zip"), unpacked = Path.Combine(Folder, "new"), old = Path.Combine(Folder, "old");
        await Download(release, zip, progress, cancel);
        await Task.Run(() => Unpack(zip, unpacked), cancel);
        File.Delete(zip);
        await Task.Run(() => Swap(unpacked, old), CancellationToken.None);
    }

    private static async Task Download(Release release, string file, Action<double> progress, CancellationToken cancel)
    {
        using var response = await http.GetAsync(release.Url, HttpCompletionOption.ResponseHeadersRead, cancel);
        response.EnsureSuccessStatusCode();
        long total = response.Content.Headers.ContentLength ?? 0, done = 0;
        using var hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        await using (var source = await response.Content.ReadAsStreamAsync(cancel))
        await using (var target = File.Create(file))
        {
            var buffer = new byte[1 << 16];
            while (true)
            {
                using var stalled = CancellationTokenSource.CreateLinkedTokenSource(cancel);
                stalled.CancelAfter(TimeSpan.FromSeconds(30));
                int n;
                try { n = await source.ReadAsync(buffer, stalled.Token); }
                catch (OperationCanceledException) when (!cancel.IsCancellationRequested) { throw new IOException("The download stopped."); }
                if (n == 0) break;
                hash.AppendData(buffer, 0, n);
                await target.WriteAsync(buffer.AsMemory(0, n), cancel);
                done += n;
                if (total > 0) progress(100.0 * done / total);
            }
        }
        if (!Convert.ToHexString(hash.GetHashAndReset()).Equals(release.Sha256, StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException("The download does not match its checksum. Nothing was changed.");
    }

    // The release may keep its files in one top folder. A name that leads out of the target folder stops everything.
    private static void Unpack(string zip, string target)
    {
        using var archive = ZipFile.OpenRead(zip);
        var launcher = archive.Entries.Where(e => e.Name.Equals("Launcher.exe", StringComparison.OrdinalIgnoreCase)).MinBy(e => e.FullName.Length)
            ?? throw new InvalidDataException("The download holds no launcher. Nothing was changed.");
        var top = launcher.FullName[..^launcher.Name.Length];
        var root = Path.GetFullPath(target) + Path.DirectorySeparatorChar;
        foreach (var entry in archive.Entries.Where(e => e.Name.Length != 0 && e.FullName.StartsWith(top, StringComparison.Ordinal)))
        {
            var path = Path.GetFullPath(Path.Combine(root, entry.FullName[top.Length..]));
            if (!path.StartsWith(root, StringComparison.OrdinalIgnoreCase)) throw new InvalidDataException("The download holds a file name that is not allowed. Nothing was changed.");
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            entry.ExtractToFile(path);
        }
    }

    private void Swap(string from, string old)
    {
        var done = new List<(string Target, string Aside)>();
        try
        {
            foreach (var file in Directory.EnumerateFiles(from, "*", SearchOption.AllDirectories).ToList())
            {
                var name = Path.GetRelativePath(from, file);
                if (name.Equals(game.Settings, StringComparison.OrdinalIgnoreCase) || name.Equals(game.Files.PathFile, StringComparison.OrdinalIgnoreCase)) continue;  // the player's own
                string target = game.InRoot(name), aside = Path.Combine(old, name);
                Directory.CreateDirectory(Path.GetDirectoryName(target)!);
                bool replaces = File.Exists(target);
                if (replaces) { Directory.CreateDirectory(Path.GetDirectoryName(aside)!); Move(target, aside); }
                done.Add((target, replaces ? aside : ""));
                Move(file, target);
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            foreach (var (target, aside) in Enumerable.Reverse(done))
                try { File.Delete(target); if (aside.Length != 0) File.Move(aside, target); }
                catch (Exception x) when (x is IOException or UnauthorizedAccessException) { }
            throw new IOException("A file could not be replaced, so the old version was put back: " + e.Message, e);
        }
    }

    // A virus scanner can hold a new file for a moment.
    private static void Move(string from, string to)
    {
        for (int attempt = 0; ; ++attempt)
            try { File.Move(from, to); return; }
            catch (Exception e) when (attempt < 20 && e is (IOException or UnauthorizedAccessException)) { Thread.Sleep(250); }
    }

    // Leftovers of an update: the old launcher is still in use while the new one starts. A folder that holds anything
    // else does not belong to the program and stays.
    public void CleanUp()
    {
        if (!Directory.Exists(Folder) || Directory.EnumerateFileSystemEntries(Folder).Any(e => Path.GetFileName(e) is not ("package.zip" or "new" or "old"))) return;
        for (int attempt = 0; attempt < 20; ++attempt)
            try { Directory.Delete(Folder, true); return; }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException) { Thread.Sleep(250); }
    }
}
