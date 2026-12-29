// Looks for a newer release and installs it, like Updater.cs on Windows. Uses the system's curl. An AppImage
// replaces its own file; everywhere else there is nothing to replace, and the launcher opens the download page.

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

inline std::string AppImage() { const char* v = std::getenv("APPIMAGE"); return v ? v : ""; }

// The newest release when it is newer than this one. Without an AppImage for this machine, `url` stays empty.
inline std::optional<Release> Check(const Game& game, const std::string& api = "https://api.github.com", const std::string& site = "https://github.com") {
    if (game.repository.empty() || game.version.empty() || !std::isdigit(static_cast<unsigned char>(game.version[0]))) return {};
    std::string answer;
    if (Run({"curl", "-sSfL", "--max-time", "8", "-A", "GameLauncher/1.0", api + "/repos/" + game.repository + "/releases/latest"}, &answer) != 0) return {};
    try {
        const Json json = Json::Parse(answer);
        const std::string tag = json["tag_name"].Text(), prefix = site + "/" + game.repository + "/releases/download/";
        Release release{tag.substr(tag.rfind('v') + 1), "", "", 0};  // no v: rfind gives npos, and npos + 1 is 0
        if (Parts(release.version) <= Parts(game.version)) return {};
        utsname machine{};
        uname(&machine);
        const std::string ending = std::string("-") + machine.machine + ".AppImage", digest = "sha256:";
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

// Downloads next to the AppImage, verifies and swaps the file in. Empty when it worked, else what went wrong.
inline std::string Install(const Release& release, const std::string& target, std::atomic<int>& percent) {
    const std::string part = target + ".part";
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
    fs::permissions(part, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add, ec);
    if (ec) return failed("The new version could not be made executable. Nothing was changed.");
    fs::rename(part, target, ec);  // the running AppImage keeps its old file until it ends
    return ec ? failed("The AppImage could not be replaced. Nothing was changed.") : std::string();
}

}  // namespace updater
