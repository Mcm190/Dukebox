#!/bin/bash
# Downloads what building a port needs, into ./build of the folder it is run in. Safe to run again.
#   dukebox/tools/fetch.sh linux      build/zig: the compiler that goes along with the program
#   dukebox/tools/fetch.sh sdl        build/linux-deps: SDL 3 from source, for distributions without it
#   dukebox/tools/fetch.sh windows    for building the Windows version on Linux: the above zig, build/zig-windows (goes
#                                     along), build/win-deps (SDL 3), build/zig-win (compiler wrappers), build/winlib
# Every download is checked against its sha256 before use.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
B="$PWD/build"; DL="$B/dl"
mkdir -p "$DL"
fetch() {  # url sha256 file
    [ -f "$DL/$3" ] || { curl -fsSL --proto '=https' -o "$DL/$3.part" "$1" && mv "$DL/$3.part" "$DL/$3"; }
    echo "$2  $DL/$3" | sha256sum -c --quiet
}
zig_linux() {
    local Z=zig-x86_64-linux-0.17.0
    [ -x "$B/zig/zig" ] && return
    fetch "https://ziglang.org/download/0.17.0/$Z.tar.xz" 1cbe9df9f27e6b78d14ccbca43b6703a404ef79ef1c463de901d7f088d4e2026 "$Z.tar.xz"
    mkdir "$B/zig" && tar -xJf "$DL/$Z.tar.xz" -C "$B/zig" --strip-components=1
}
case "${1:-}" in
linux) zig_linux; echo "ok: build/zig" ;;
sdl)
    S=SDL3-3.4.22
    if [ ! -d "$B/linux-deps/include/SDL3" ]; then
        fetch "https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/$S.tar.gz" 60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427 "$S.tar.gz"
        tar -xzf "$DL/$S.tar.gz" -C "$DL"
        cmake -S "$DL/$S" -B "$B/sdl3" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$B/linux-deps" \
              -DCMAKE_INSTALL_LIBDIR=lib -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_EXAMPLES=OFF -DSDL_TESTS=OFF
        cmake --build "$B/sdl3" && cmake --install "$B/sdl3" > /dev/null
    fi
    echo "ok: build/linux-deps (configure with -DCMAKE_PREFIX_PATH=\$PWD/build/linux-deps)" ;;
windows)
    zig_linux
    Z=zig-x86_64-windows-0.17.0
    if [ ! -f "$B/zig-windows/zig.exe" ]; then
        fetch "https://ziglang.org/download/0.17.0/$Z.zip" b5663f69581dcf391293fbf16c06cb80d81d806545ce618b4d0bab7f0eb8c428 "$Z.zip"
        unzip -q "$DL/$Z.zip" -d "$DL" && mv "$DL/$Z" "$B/zig-windows"
    fi
    S=SDL3-devel-3.4.22-mingw
    if [ ! -d "$B/win-deps/SDL3" ]; then
        fetch "https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/$S.tar.gz" ae41d22d9ce52214e9d691415caaa1205d9e3eedd0a903a87b0202dba73975c0 "$S.tar.gz"
        mkdir -p "$B/win-deps" && tar -xzf "$DL/$S.tar.gz" -C "$DL" && mv "$DL/SDL3-3.4.22/x86_64-w64-mingw32" "$B/win-deps/SDL3"
    fi
    # CMake wants one program per tool.
    W="$B/zig-win"; mkdir -p "$W/include"
    for t in cc c++; do printf '#!/bin/sh\nexec "%s" %s -target x86_64-windows-gnu -isystem "%s/include" "$@"\n' "$B/zig/zig" "$t" "$W" > "$W/$t"; done
    for t in ar ranlib rc; do printf '#!/bin/sh\nexec "%s" %s "$@"\n' "$B/zig/zig" "$t" > "$W/$t"; done
    chmod +x "$W"/cc "$W"/c++ "$W"/ar "$W"/ranlib "$W"/rc
    # Windows headers are case-insensitive and code spells them as MSVC does: forwarders to MinGW's names.
    for h in Windows.h ShlObj.h Psapi.h DbgHelp.h; do echo "#include <$(echo "$h" | tr 'A-Z' 'a-z')>" > "$W/include/$h"; done
    [ -f "$B/winlib/link.args" ] || python3 "$HERE/make_winlibs.py" "$B/zig/zig" "$B/winlib"
    echo "ok: configure with -DCMAKE_TOOLCHAIN_FILE=<dukebox>/cmake/zig-windows.cmake" ;;
*) echo "usage: $0 linux|sdl|windows" >&2; exit 1 ;;
esac
