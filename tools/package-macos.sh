#!/usr/bin/env bash
# Packs a finished macOS build into an app in a disk image, with the launcher.
#
#   tools/package-macos.sh --sdk <installed SDK> --sdl <SDL3 source> --build <game build folder> --version <v> [--out <dir>]
#
# --build is the folder with gowj, librexgpu-xenos.dylib and vulkan/ (the Vulkan loader and MoltenVK).
# No game data goes into the package. The app is signed ad hoc, so macOS asks once before it opens it.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=$repo/out/macos
while [ $# -gt 0 ]; do
    case $1 in
        --sdk) sdk=$2 ;; --sdl) sdl=$2 ;; --build) build=$2 ;; --version) version=$2 ;; --out) out=$2 ;;
        *) echo "Unknown option $1" >&2; exit 1 ;;
    esac
    shift 2
done
name="Gears of War Judgment"
shell=$repo/launcher/shell
stage=$out/stage
app=$stage/$name.app
res=$app/Contents/Resources
rm -rf "${stage:?}"
mkdir -p "$app/Contents/MacOS" "$res/usr/bin/config" "$res/usr/lib" "$res/usr/share/launcher/art" "$res/usr/share/launcher/fonts"

cp "$build/gowj" "$build"/librexgpu-xenos.dylib "$build/gamecontrollerdb.txt" "$res/usr/bin/"
cp -R "$build/vulkan" "$res/usr/bin/"
cp "$sdk"/lib/librexruntime*.dylib "$res/usr/lib/"
cp "$repo/config/gowj.default.toml" "$res/usr/bin/config/"
cp "$repo/config/gowj.default.toml" "$repo/THIRD_PARTY_NOTICES.txt" "$repo/LICENSE" "$res/usr/share/launcher/"
cp "$shell"/art/*.jpg "$res/usr/share/launcher/art/"
cp "$shell"/posix/*.ttf "$shell/posix/OFL.txt" "$res/usr/share/launcher/fonts/"
sed "s/@VERSION@/$version/" "$shell/game.json" > "$res/usr/share/launcher/launcher.json"
printf 'APP_ID=GearsOfWarJudgment\nAPP_VERSION=%s\nAPP_HOME_VARIABLE=GOWJ_HOME\n' "$version" > "$res/usr/share/launcher/app.env"
install -m755 "$shell/posix/AppRun" "$res/AppRun"
printf '#!/bin/sh\ncd "$GOWJ_HOME" && exec "$(cd "$(dirname "$0")" && pwd)/gowj" "$@"\n' > "$res/usr/bin/start-game"
printf '#!/bin/bash\n# The app may sit in a read-only place, so the data goes to the usual folder.\nexport LAUNCHER_ROOT="${LAUNCHER_ROOT:-$HOME/Library/Application Support/GearsOfWarJudgment}"\nAPPDIR=$(cd -- "$(dirname -- "$0")/../Resources" && pwd)\nexport APPDIR\nexec "$APPDIR/AppRun" "$@"\n' > "$app/Contents/MacOS/GearsOfWarJudgment"
chmod 755 "$res/usr/bin/start-game" "$app/Contents/MacOS/GearsOfWarJudgment"

cmake -S "$shell/posix" -B "$out/launcher" -DIMGUI_DIR="$repo/third_party/imgui" -DSDL3_SOURCE="$sdl" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=13.3
cmake --build "$out/launcher" -j "$(getconf _NPROCESSORS_ONLN)"
cp "$out/launcher/launcher" "$res/usr/bin/launcher"

cat > "$app/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleName</key><string>$name</string>
<key>CFBundleIdentifier</key><string>io.github.overkilllabs3.gears-judgement-recomp</string>
<key>CFBundleExecutable</key><string>GearsOfWarJudgment</string>
<key>CFBundleIconFile</key><string>icon</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>$version</string>
<key>CFBundleVersion</key><string>$version</string>
<key>LSMinimumSystemVersion</key><string>13.3</string>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
PLIST
sips -s format icns "$shell/posix/icon.png" --out "$res/icon.icns" > /dev/null 2>&1 || echo 'No icon made.'

# The build tree's folders must not stay in the programs; each one finds the runtime in usr/lib.
for file in "$res/usr/bin/gowj" "$res"/usr/bin/*.dylib "$res"/usr/lib/*.dylib; do
    otool -l "$file" | awk '/cmd LC_RPATH/ {getline; getline; print $2}' | while read -r path; do
        case $path in @*) ;; *) install_name_tool -delete_rpath "$path" "$file" ;; esac
    done
    otool -l "$file" | grep -q '@loader_path/../lib' || install_name_tool -add_rpath '@loader_path/../lib' "$file"
done
bad=$(find "$res" -type f \( -name '*.dylib' -o -perm -u+x \) -exec sh -c 'file -b "$1" | grep -q Mach-O && otool -L "$1" | tail -n +2' _ {} \; |
    awk '{print $1}' | grep -vE '^(/usr/lib/|/System/|@rpath/|@loader_path/|@executable_path/)' || true)
[ -z "$bad" ] || { echo "The package still points outside itself: $bad" >&2; exit 1; }

# install_name_tool broke the signatures, and Apple silicon refuses unsigned code.
find "$res" -type f \( -name '*.dylib' -o -perm -u+x \) | while read -r file; do
    if file -b "$file" | grep -q Mach-O; then codesign --force --sign - "$file"; fi
done
codesign --force --sign - "$app"
codesign --verify --strict "$app"
ln -s /Applications "$stage/Applications"
image=$out/GearsOfWarJudgment-$version-macos.dmg
rm -f "$image"
hdiutil create -volname "$name" -srcfolder "$stage" -format UDZO -ov "$image" > /dev/null
echo "$image"
