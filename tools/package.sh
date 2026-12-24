#!/bin/bash
# Packages a finished build of a port, for download. Run from the port's folder:
#   dukebox/tools/package.sh windows PROGRAM VERSION FOLDER OUT    -> OUT/PROGRAM-VERSION-windows-x64.zip
#   dukebox/tools/package.sh linux   PROGRAM VERSION FOLDER OUT    -> OUT/PROGRAM-VERSION-x86_64.AppImage
# FOLDER holds the built program. Needs in the port's folder: LICENSE, README.md, and for Linux res/icon_256.png.
# TITLE is the name shown in menus. For Linux: appimagetool on PATH or in $APPIMAGETOOL; APPDIR_ONLY=1 stops before it.
# Nothing from the game is in either package: the player's disc is translated on their PC.
set -euo pipefail
platform="$1"; program="$2"; version="$3"; build="$(cd "$4" && pwd)"; out="$5"
duke="$(cd "$(dirname "$0")/.." && pwd)"
mkdir -p "$out"; out="$(cd "$out" && pwd)"
stage="$(mktemp -d "$out/stage-XXXXXX")"
common() {
    mkdir -p "$1/licenses"
    cp -rL "$build/builder" "$build/ui" "$1/"
    [ ! -d "$1/builder/zig/doc" ] || rm -r "$1/builder/zig/doc"
    cp "$build"/*.toml LICENSE README.md "$1/"
    cp "$duke/THIRD_PARTY_NOTICES.md" "$1/"
    cp -r "$duke/licenses/." "$1/licenses/"
}
case "$platform" in
windows)
    app="$stage/$program"; mkdir "$app"
    cp "$build/$program.exe" "$build/SDL3.dll" "$app/"
    [ ! -f recomplauncher.json ] || cp recomplauncher.json "$app/"
    common "$app"
    file="$out/$program-$version-windows-x64.zip"
    (cd "$stage" && zip -qr -9 - "$program") > "$file" ;;
linux)
    app="$stage/AppDir"; name="$(echo "$program" | tr 'A-Z' 'a-z')"
    mkdir -p "$app/usr/bin" "$app/usr/lib" "$app/usr/share/icons/hicolor/256x256/apps"
    cp "$build/$program" "$app/usr/bin/"; strip "$app/usr/bin/$program"
    [ ! -f recomplauncher.json ] || cp recomplauncher.json "$app/"
    common "$app/usr/bin"
    cp -L "$(ldd "$build/$program" | awk '/libSDL3.so.0/ {print $3}')" "$app/usr/lib/libSDL3.so.0"
    cp res/icon_256.png "$app/$name.png"
    cp res/icon_256.png "$app/usr/share/icons/hicolor/256x256/apps/$name.png"
    printf '[Desktop Entry]\nType=Application\nName=%s\nExec=%s\nIcon=%s\nCategories=Game;\nTerminal=false\n' "${TITLE:-$program}" "$program" "$name" > "$app/$name.desktop"
    printf '#!/bin/sh\nhere="$(dirname "$(readlink -f "$0")")"\nexport LD_LIBRARY_PATH="$here/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"\nexec "$here/usr/bin/%s" "$@"\n' "$program" > "$app/AppRun"
    chmod +x "$app/AppRun"
    if [ -n "${APPDIR_ONLY:-}" ]; then echo "$app"; exit 0; fi
    file="$out/$program-$version-x86_64.AppImage"
    ARCH=x86_64 "${APPIMAGETOOL:-appimagetool}" ${APPIMAGE_RUNTIME:+--runtime-file "$APPIMAGE_RUNTIME"} --no-appstream "$app" "$file" >/dev/null ;;
*) echo "usage: $0 windows|linux PROGRAM VERSION FOLDER OUT" >&2; exit 1 ;;
esac
rm -r "$stage"
echo "$file"
