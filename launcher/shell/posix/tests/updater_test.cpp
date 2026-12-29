// Looks for a release on a test server and installs it: updater_test <installed version> <server>
#include "../updater.hpp"

#include <iostream>

int main(int, char** arguments) {
    Game game;
    game.version = arguments[1];
    game.repository = "owner/game";
    const auto release = updater::Check(game, arguments[2], arguments[2]);
    if (!release) { std::cout << "nothing newer\n"; return 0; }
    if (release->url.empty()) { std::cout << release->version << " without a package\n"; return 0; }
    if (updater::Target().empty()) { std::cout << release->version << " cannot replace this\n"; return 0; }
    std::atomic<int> percent{0};
    const std::string problem = updater::Install(*release, updater::Target(), percent);
    std::cout << (problem.empty() ? "installed " + release->version : problem) << "\n";
}
