#!/usr/bin/env bash
# Packs a finished Linux build into one AppImage, with the launcher.
#
#   tools/package-linux.sh --sdk <installed SDK> --sdl <SDL3 source> --build <game build folder> --version <v> [--out <dir>]
#
# --sdk is the folder with lib/librexruntime.so, --build the folder with gowj and librexgpu-xenos.so.
# No game data goes into the package. Build on the oldest system you want to support: its glibc is the minimum.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=$repo/out/linux
while [ $# -gt 0 ]; do
    case $1 in
        --sdk) sdk=$2 ;; --sdl) sdl=$2 ;; --build) build=$2 ;; --version) version=$2 ;; --out) out=$2 ;;
        *) echo "Unknown option $1" >&2; exit 1 ;;
    esac
    shift 2
done
stage=$out/stage
rm -rf "${stage:?}"
mkdir -p "$stage/usr/bin/config" "$stage/usr/lib" "$stage/usr/share/launcher" "$out/launcher"

install -s -m755 "$build/gowj" "$stage/usr/bin/gowj"
install -s -m755 "$build/librexgpu-xenos.so" "$stage/usr/bin/librexgpu-xenos.so"
for library in "$sdk"/lib/librexruntime.so*; do cp -a "$library" "$stage/usr/lib/"; done
strip --strip-unneeded "$(readlink -f "$stage/usr/lib/librexruntime.so")"
cp "$repo/config/gowj.default.toml" "$stage/usr/bin/config/"
cp "$repo/config/gowj.default.toml" "$repo/THIRD_PARTY_NOTICES.txt" "$repo/LICENSE" "$stage/usr/share/launcher/"
cp "$build/gamecontrollerdb.txt" "$stage/usr/bin/"
cat > "$stage/usr/bin/start-game" <<'START'
#!/bin/sh
# GOWJ_HOME, set by AppRun, holds settings, saves and logs.
cd "$GOWJ_HOME" && exec "$(dirname -- "$(readlink -f "$0")")/gowj" "$@"
START
chmod 755 "$stage/usr/bin/start-game"

cmake -S "$repo/launcher/shell/posix" -B "$out/launcher" -G Ninja -DIMGUI_DIR="$repo/third_party/imgui" -DSDL3_SOURCE="$sdl" -DCMAKE_BUILD_TYPE=Release
cmake --build "$out/launcher"
bash "$repo/launcher/shell/posix/build-appimage.sh" --id GearsOfWarJudgment --title "Gears of War: Judgment" \
    --version "$version" --stage "$stage" --game "$repo/launcher/shell/game.json" --art "$repo/launcher/shell/art" \
    --launcher "$out/launcher/launcher" --out "$out" --home-variable GOWJ_HOME
