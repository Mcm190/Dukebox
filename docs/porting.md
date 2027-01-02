# Porting a game

You need a disc image you made of your own copy, and Linux to build on (the Windows version is built there as well).

## 1. Look at it

```sh
dukebox-translate default.xbe --config game.toml --info      # functions, jump tables, what was not understood
dukebox-translate default.xbe --config game.toml --symbols   # library functions that were recognised
```

`game.toml` holds addresses and names, nothing from the game:

```toml
[game]
id = "mygame"                       # names of files and folders
code_hash = "0123456789ABCDEF"      # printed by --info: which game this is, whatever the dump looks like
prefer = "PRESS START"              # only if the disc has several programs with the same code: text in the right one

[code]
sections = [".text", "D3D", "DSOUND", "XPP"]   # sections that hold code
mmio = ["D3D", "DSOUND", "XPP"]     # libraries that touch hardware
data = [[0x100FC0, 0x105700]]       # tables among the code
seeds = [0x12340]                   # functions nothing calls directly and that were missed
hooks = [0x56820]                   # functions your port wants to hook

[symbols]                           # library functions the signatures missed
D3D_UnInit = 0xFB970
```

## 2. Boot it

Translate, compile, run, without launcher or package:

```sh
dukebox-translate default.xbe --config game.toml --out gen --shards 64
zig cc -shared -fPIC -O2 -std=gnu11 -fwrapv -fno-strict-aliasing -ffp-contract=off -Iruntime/include gen/*.c -o game.so
dukebox-boot ./game.so game.iso default.xbe --window
```

A function that was not translated stops the program with its address: put it into `seeds`. `--trace` logs the kernel
calls. `--validate` turns on Vulkan's validation layer. `--shots DIR 60` saves every 60th picture.

## 3. Make it a program

```cmake
add_subdirectory(dukebox)
duke_add_port(MyGameRecomp ID mygame CONFIG game.toml THEME launcher
  ICON icon_256.png ICON_ICO icon.ico SOURCES main.cpp)
```

```cpp
#include <dukebox/app.h>

static const duke::app::PortInfo port = [] {
    duke::app::PortInfo p;
    p.id = "mygame";
    p.title = "My Game";
    p.window = "My Game";
    p.version = "0.1.0";
    p.disc_name = "My Game (USA) for the original Xbox";
    p.controls[duke::input::RT] = "Accelerate";   // shown in the Controls tab
    p.start = [](const duke::app::Settings&) { /* hooks */ };
    return p;
}();
int main(int argc, char** argv) { return duke::app::main(argc, argv, port); }
```

`launcher/theme.toml` has the title and colours, `launcher/backdrop.png` the picture behind them.

Put `zig` where `DUKE_ZIG_DIR` points (`tools/fetch.sh linux`): the program compiles the game with it.

## 4. Hooks

```cpp
duke::hook(0x56820, [](DukeCtx* c) {     // instead of the function; [esp] is the return address
    // before
    duke::original(0x56820)(c);          // the game's own
    // after
});
```

`duke::r32(address)`, `rd<float>()`, `w32()` read and write the game's memory. `c->r[DUKE_ECX]` is a register, `duke::arg(c, 0)`
an argument on the stack, and `duke::ret(c, value, arguments)` returns without calling the original.

- **Things that vanish at the sides of a wide picture** are the game's own visibility tests: widen their angle by
  `duke::gpu::picture_shape`.
- **HUD at the edges**: set `duke::gpu::hud_place` around the functions that draw its parts, and `p.hud_edges = true`.
- **Cheats**: `p.cheats = {{"unlock_all", "Unlock everything", "What it does."}}` adds a switch to the General tab. Read the
  setting of that name in `p.apply`.
- **Draw distance**: read the setting `draw_distance` in `p.apply`, and `p.draw_distance = true`.

## 5. Watch it from outside

`--control FILE` takes commands from a script: `press A 10`, `shot a.png`, `draws list.txt`, `peek 2219F4 4`, `key F1`. The list is
at the top of [app/src/control.cpp](../app/src/control.cpp).

## 6. Package it

```sh
dukebox/tools/package.sh linux   MyGameRecomp 0.1.0 build     dist
dukebox/tools/fetch.sh windows
cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=$PWD/dukebox/cmake/zig-windows.cmake
cmake --build build-win
dukebox/tools/package.sh windows MyGameRecomp 0.1.0 build-win dist
```

Never commit or ship a disc image, an XBE, or generated code.
