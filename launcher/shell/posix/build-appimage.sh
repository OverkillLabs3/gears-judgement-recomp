#!/usr/bin/env bash
# Packs a staged program and the launcher into an AppImage.
#
#   build-appimage.sh --id <name> --title <name> --version <v> --stage <dir> --game <game.json> --art <dir>
#                     --launcher <built launcher> --out <dir> [--home-variable <name>]
#
# <stage> holds usr/bin/start-game, which starts the game, and what it needs. glibc, the Vulkan driver and
# the display and sound libraries stay those of the host, so build on the oldest system you want to support.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
home_variable=
while [ $# -gt 0 ]; do
    case $1 in
        --id) id=$2 ;; --title) title=$2 ;; --version) version=$2 ;; --stage) stage=$2 ;; --game) game=$2 ;;
        --art) art=$2 ;; --launcher) launcher=$2 ;; --out) out=$2 ;; --home-variable) home_variable=$2 ;;
        *) echo "Unknown option $1" >&2; exit 1 ;;
    esac
    shift 2
done
for tool in mksquashfs curl patchelf; do command -v "$tool" >/dev/null || { echo "Need $tool." >&2; exit 1; }; done
[ -x "$stage/usr/bin/start-game" ] || { echo "$stage/usr/bin/start-game is missing." >&2; exit 1; }
arch=$(uname -m)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
app=$work/AppDir
mkdir -p "$app/usr/share/launcher/art" "$app/usr/share/launcher/fonts" "$app/usr/lib" "$out"
cp -a "$stage/usr" "$app/"
install -m755 "$launcher" "$app/usr/bin/launcher"
install -m755 "$here/AppRun" "$app/AppRun"
cp "$art"/*.jpg "$app/usr/share/launcher/art/"
cp "$here"/*.ttf "$here/OFL.txt" "$app/usr/share/launcher/fonts/"
sed "s/@VERSION@/$version/" "$game" > "$app/usr/share/launcher/launcher.json"
printf 'APP_ID=%q\nAPP_VERSION=%q\nAPP_HOME_VARIABLE=%q\n' "$id" "$version" "$home_variable" > "$app/usr/share/launcher/app.env"
printf '[Desktop Entry]\nType=Application\nName=%s\nExec=AppRun\nIcon=%s\nCategories=Game;\n' "$title" "$id" > "$app/$id.desktop"
cp "$here/icon.png" "$app/$id.png"
ln -s "$id.png" "$app/.DirIcon"

# Bundle what is neither part of the program nor a basic part of every desktop system.
keep='^(ld-linux.*|libc|libm|libdl|libpthread|librt|libresolv|libutil|libvulkan|libGL.*|libEGL.*|libGLX.*|libdrm.*|libgbm|libX.*|libxcb.*|libxkbcommon.*|libwayland.*|libasound|libpulse.*|libpipewire.*|libdbus.*|libudev|libsystemd)\.so'
find "$app/usr" -type f \( -name '*.so*' -o -perm -u+x \) -print0 | while IFS= read -r -d '' file; do
    LD_LIBRARY_PATH="$app/usr/lib" ldd "$file" 2>/dev/null || true
done | awk '$2 == "=>" && $3 ~ /^\// {print $1, $3}' | sort -u | while read -r name path; do
    case $path in "$app"/*) continue ;; esac
    [[ $name =~ $keep ]] || cp -nL "$path" "$app/usr/lib/$name"
done
for file in "$app"/usr/lib/*.so*; do [ -f "$file" ] && patchelf --set-rpath '$ORIGIN' "$file" 2>/dev/null || true; done
if LD_LIBRARY_PATH="$app/usr/lib" ldd "$app"/usr/bin/* 2>/dev/null | grep 'not found'; then echo 'Libraries are missing.' >&2; exit 1; fi

runtime=${APPIMAGE_RUNTIME:-$out/runtime-$arch}
[ -f "$runtime" ] || curl -sSfL -o "$runtime" "https://github.com/AppImage/type2-runtime/releases/download/continuous/runtime-$arch"
target=$out/$id-$version-$arch.AppImage
mksquashfs "$app" "$work/fs" -root-owned -noappend -comp zstd -quiet
cat "$runtime" "$work/fs" > "$target"
chmod +x "$target"
echo "$target"
