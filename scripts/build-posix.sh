#!/usr/bin/env bash
# Builds Gears of War: Judgment for Linux (x86-64, ARM64) or macOS (Apple silicon) and packs the release file.
#
#   scripts/build-posix.sh [--version <v>] [--jobs <n>] [--no-package]
#
# Needs game/default.xex from your own copy of the game, git, cmake 3.25, ninja, python3 and clang 19 or newer.
# The first run downloads the ReXGlue SDK, compiles it, translates default.xex into C++ and compiles that.
# Everything lands in out/. The packages (see BUILDING.md, "Linux and macOS"):
#   Linux   out/linux/GearsOfWarJudgment-<v>-<arch>.AppImage
#   macOS   out/macos/GearsOfWarJudgment-<v>-macos.dmg
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$repo"
version=$(sed -n '1s/.* v\{0,1\}\([0-9][0-9.]*\).*/\1/p' docs/RELEASE_NOTES.md)
jobs=$(getconf _NPROCESSORS_ONLN)
package=1
while [ $# -gt 0 ]; do
    case $1 in
        --version) version=$2; shift ;; --jobs) jobs=$2; shift ;; --no-package) package=0 ;;
        *) echo "Unknown option $1" >&2; exit 1 ;;
    esac
    shift
done
case $(uname -s)-$(uname -m) in
    Linux-x86_64) preset=linux-amd64 ;;
    Linux-aarch64) preset=linux-arm64 ;;
    Darwin-arm64) preset=mac-arm64 ;;
    *) echo "No build for $(uname -s) on $(uname -m)." >&2; exit 1 ;;
esac
step() { printf '\n== %s\n' "$1"; }
for tool in git cmake ninja python3 clang clang++; do
    command -v "$tool" > /dev/null || { echo "$tool was not found." >&2; exit 1; }
done
# clang 18 does not get std::expected from libstdc++, which the SDK uses.
[ "$(uname -s)" != Linux ] || [ "$(clang -dumpversion | cut -d. -f1)" -ge 19 ] || { echo "clang 19 or newer is needed, this is $(clang -dumpversion)." >&2; exit 1; }
[ -f game/default.xex ] || { echo "game/default.xex is missing. Copy it from your own copy of the game." >&2; exit 1; }

# ---- the SDK: the same commit and patches as scripts/build-gpu.ps1
sdk_url=$(sed -n "s/^\$SdkUrl = '\(.*\)'.*/\1/p" scripts/build-gpu.ps1)
sdk_commit=$(sed -n "s/^\$SdkCommit = '\(.*\)'.*/\1/p" scripts/build-gpu.ps1)
work=$repo/out/posix
sdk=$work/rexglue-sdk
mkdir -p "$work"
if command -v sha256sum > /dev/null; then sum=sha256sum; else sum='shasum -a 256'; fi
want="$sdk_commit $(find gpu/patches gpu/files -type f | LC_ALL=C sort | xargs cat | $sum)"
if [ ! -d "$sdk/.git" ]; then
    step "Cloning the ReXGlue SDK ($sdk_commit)"
    git clone --filter=blob:none "$sdk_url" "$sdk"
fi
if [ "$(cat "$work/patched.txt" 2> /dev/null)" != "$want" ]; then
    step 'Preparing the SDK sources'
    git -C "$sdk" checkout -f "$sdk_commit"
    git -C "$sdk" clean -fdq -e out
    git -C "$sdk" submodule update --init --recursive --depth 1 --jobs 8
    git -C "$sdk" submodule foreach -q --recursive 'git checkout -q -f .'  # some patches change MoltenVK
    for patch in gpu/patches/*.patch; do
        git -C "$sdk" apply --ignore-whitespace --whitespace=nowarn "$repo/$patch"
    done
    cp -R gpu/files/. "$sdk/"
    mkdir -p "$sdk/src/graphics/vulkan/smaa" && cp third_party/smaa/{AreaTex,SearchTex}.h "$sdk/src/graphics/vulkan/smaa/"
    printf '%s' "$want" > "$work/patched.txt"
fi
# Without this the programs only start on the macOS they were built on. The app says the same number (package-macos.sh).
system=()
[ "$preset" != mac-arm64 ] || system=(-DCMAKE_OSX_DEPLOYMENT_TARGET=13.3)
step 'Building the runtime'
(cd "$sdk" && cmake --preset "$preset" ${system[@]+"${system[@]}"} && cmake --build --preset "$preset-release" --target install -j "$jobs")
installed=$sdk/out/install/$preset

# ---- the game
step 'Generating C++ from default.xex'
# The translator only looks at default.xex and the manifest; after a change of its own patches it has to be told.
again=
[ "$(cat "$work/translated.txt" 2> /dev/null)" = "$want" ] || again=--ignore-stamp
"$installed/bin/rexglue" codegen $again gowj_manifest.toml
printf '%s' "$want" > "$work/translated.txt"
step 'Building the game (about 240 large files)'
build=$work/game-$preset
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    "-DCMAKE_PREFIX_PATH=$installed" -DGOWJ_PACKAGE=OFF ${system[@]+"${system[@]}"}
# The freshness check fails once if a source patcher ran after ninja planned its work; the second build settles it.
cmake --build "$build" --target gowj -j "$jobs" || cmake --build "$build" --target gowj -j "$jobs"

[ "$package" = 1 ] || exit 0
step 'Packaging'
case $preset in
    linux-*) bash tools/package-linux.sh --sdk "$installed" --sdl "$sdk/thirdparty/sdl3" --build "$build" --version "$version" ;;
    mac-*) bash tools/package-macos.sh --sdk "$installed" --sdl "$sdk/thirdparty/sdl3" --build "$build" --version "$version" ;;
esac
