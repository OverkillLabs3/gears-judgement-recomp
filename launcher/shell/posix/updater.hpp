// Looks for a newer release and installs it, like Updater.cs on Windows. Uses the system's curl. An AppImage
// replaces its own file, a macOS app itself. Where neither can be replaced the launcher opens the download page.

#pragma once

#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>

#include "config.hpp"

namespace updater {

struct Release { std::string version, url, sha256; double size = 0; };

inline std::vector<int> Parts(const std::string& version) {
    std::vector<int> parts;
    for (size_t at = 0; at < version.size();) {
        parts.push_back(std::atoi(version.c_str() + at));
        at = version.find('.', at);
        at = at == std::string::npos ? version.size() : at + 1;
    }
    parts.resize(4);
    return parts;
}

// Runs a system program without the libraries of the AppImage. Returns its exit code, and its output in `out`.
inline int Run(std::vector<std::string> command, std::string* out = nullptr) {
    int pipes[2];
    if (pipe(pipes) != 0) return -1;
    std::vector<char*> arguments;
    for (auto& a : command) arguments.push_back(a.data());
    arguments.push_back(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(pipes[1], 1);
        close(pipes[0]);
        close(pipes[1]);
        unsetenv("LD_LIBRARY_PATH");
        execvp(arguments[0], arguments.data());
        _exit(127);
    }
    close(pipes[1]);
    char buffer[4096];
    for (ssize_t n; pid > 0 && (n = read(pipes[0], buffer, sizeof(buffer))) > 0;) if (out) out->append(buffer, size_t(n));
    close(pipes[0]);
    int state = -1;
    if (pid > 0) waitpid(pid, &state, 0);
    return pid > 0 && WIFEXITED(state) ? WEXITSTATUS(state) : -1;
}

// The AppImage or the app this launcher runs from. Empty when it cannot be replaced, as in a disk image.
inline std::string Target() {
#ifdef __APPLE__
    const char* data = std::getenv("LAUNCHER_DATA");  // <app>/Contents/Resources/launcher
    const fs::path app = data ? fs::path(data).parent_path().parent_path().parent_path() : fs::path();
    return app.extension() == ".app" && access(app.parent_path().c_str(), W_OK) == 0 ? app.string() : "";
#else
    const char* image = std::getenv("APPIMAGE");
    return image ? image : "";
#endif
}

[[noreturn]] inline void Restart(const std::string& target) {
    unsetenv("LD_LIBRARY_PATH");
#ifdef __APPLE__
    execl("/usr/bin/open", "open", "-n", target.c_str(), nullptr);
#else
    execl(target.c_str(), target.c_str(), nullptr);
#endif
    _exit(1);
}

// The newest release when it is newer than this one. Without a package for this system, `url` stays empty.
inline std::optional<Release> Check(const Game& game, const std::string& api = "https://api.github.com", const std::string& site = "https://github.com") {
    if (game.repository.empty() || game.version.empty() || !std::isdigit(static_cast<unsigned char>(game.version[0]))) return {};
    std::string answer;
    if (Run({"curl", "-sSfL", "--max-time", "8", "-A", "GameLauncher/1.0", api + "/repos/" + game.repository + "/releases/latest"}, &answer) != 0) return {};
    try {
        const Json json = Json::Parse(answer);
        const std::string tag = json["tag_name"].Text(), prefix = site + "/" + game.repository + "/releases/download/";
        Release release{tag.substr(tag.rfind('v') + 1), "", "", 0};  // no v: rfind gives npos, and npos + 1 is 0
        if (Parts(release.version) <= Parts(game.version)) return {};
#ifdef __APPLE__
        const std::string ending = "-macos.dmg";
#else
        utsname machine{};
        uname(&machine);
        const std::string ending = std::string("-") + machine.machine + ".AppImage";
#endif
        const std::string digest = "sha256:";
        for (const auto& asset : json["assets"].items) {
            const std::string url = asset["browser_download_url"].Text(), sum = asset["digest"].Text();
            if (url.rfind(prefix, 0) == 0 && url.size() > ending.size() && url.compare(url.size() - ending.size(), ending.size(), ending) == 0 && sum.rfind(digest, 0) == 0)
                release = {release.version, url, sum.substr(digest.size()), asset["size"].Num()};
        }
        return release;
    } catch (const std::exception&) {
        return {};
    }
}

#ifdef __APPLE__
// Takes the app out of the disk image, checks its signature and puts it in the place of the old one.
inline std::string ReplaceApp(const std::string& image, const fs::path& target) {
    const std::string mounted = image + ".mount", fresh = target.string() + ".new", old = target.string() + ".old";
    std::error_code ec;
    fs::remove_all(fresh, ec);
    fs::remove_all(old, ec);
    if (Run({"hdiutil", "attach", "-nobrowse", "-readonly", "-mountpoint", mounted, image}) != 0) return "The disk image could not be opened. Nothing was changed.";
    std::string app;
    for (const auto& entry : fs::directory_iterator(mounted, ec)) if (entry.path().extension() == ".app") app = entry.path().string();
    const bool copied = !app.empty() && Run({"ditto", app, fresh}) == 0 && Run({"codesign", "--verify", "--deep", "--strict", fresh}) == 0;
    Run({"hdiutil", "detach", "-force", mounted});
    if (copied) fs::rename(target, old, ec);
    if (!copied || ec) {
        fs::remove_all(fresh, ec);
        return copied ? "macOS does not allow the app to be replaced. Nothing was changed." : "The new version is not complete. Nothing was changed.";
    }
    fs::rename(fresh, target, ec);
    if (ec) {
        fs::rename(old, target, ec);
        return "The app could not be replaced, so the old version was put back.";
    }
    fs::remove_all(old, ec);
    return {};
}
#endif

// Downloads, verifies and swaps the new version in. Empty when it worked, else what went wrong.
inline std::string Install(const Release& release, const std::string& target, std::atomic<int>& percent) {
#ifdef __APPLE__
    char folder[] = "/tmp/launcher-update-XXXXXX";
    if (!mkdtemp(folder)) return "There is no place for the download.";
    const std::string part = std::string(folder) + "/package.dmg";
#else
    const std::string part = target + ".part";
#endif
    std::error_code ec;
    fs::remove(part, ec);
    const pid_t watcher = fork();
    if (watcher == 0) {
        unsetenv("LD_LIBRARY_PATH");
        execlp("curl", "curl", "-sSfL", "--speed-limit", "1", "--speed-time", "30", "-A", "GameLauncher/1.0", "-o", part.c_str(), release.url.c_str(), nullptr);
        _exit(127);
    }
    if (watcher < 0) return "The download could not be started.";
    int state = 0;
    while (waitpid(watcher, &state, WNOHANG) == 0) {
        const auto done = fs::file_size(part, ec);
        if (!ec && release.size > 0) percent = std::min(100, int(100 * double(done) / release.size));
        usleep(100000);
    }
    const auto failed = [&](const char* why) { std::error_code e; fs::remove(part, e); return std::string(why); };
    if (!WIFEXITED(state) || WEXITSTATUS(state) != 0) return failed("The download did not finish.");
#ifdef __APPLE__
    std::vector<std::string> sum{"shasum", "-a", "256", part};
#else
    std::vector<std::string> sum{"sha256sum", part};
#endif
    std::string found;
    if (Run(sum, &found) != 0 || release.sha256.size() != 64 || found.find(release.sha256) == std::string::npos) return failed("The download does not match its checksum. Nothing was changed.");
#ifdef __APPLE__
    const std::string problem = ReplaceApp(part, target);
    fs::remove_all(folder, ec);
    return problem;
#else
    fs::permissions(part, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add, ec);
    if (ec) return failed("The new version could not be made executable. Nothing was changed.");
    fs::rename(part, target, ec);  // the running AppImage keeps its old file until it ends
    return ec ? failed("The AppImage could not be replaced. Nothing was changed.") : std::string();
#endif
}

}  // namespace updater
