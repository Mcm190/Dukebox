# Dukebox

**Turn original Xbox games into native PC programs.**

Dukebox is a static recompilation toolchain. It reads an Xbox executable, translates its x86 code to C ahead of time,
and links the result with a runtime that stands in for the console: the kernel, the NV2A graphics chip (on Vulkan) and
the MCPX audio chip. The result is an ordinary Linux or Windows program, not an emulator running a game image.

Named after the Duke, the original Xbox's enormous controller.

> **Status: early.** Being built alongside its first game, Crazy Taxi 3: High Roller. The translator, the kernel and the
> file systems work well enough to boot it to graphics start-up; graphics and audio are in progress. Interfaces will change.

## Goals

1. **Accuracy.** The game's own code runs unmodified, including its copies of Direct3D and DirectSound. Dukebox stands in
   for the *hardware* those libraries drive, so there is no per-game guesswork about what an API call should have done.
   Whatever the translator can't prove it understands stops with a clear message; nothing is silently skipped.
2. **Speed.** Translation happens once, ahead of time, and an optimising compiler does the rest. Registers and flags become
   local variables, calls become calls, and memory accesses are plain loads and stores with no bounds or page checks.
3. **Portability.** Generated code is C with no assembler and no JIT. Everything system-specific sits behind one small file per
   concern. x86-64 Linux and Windows today; the ABI is kept free of anything that would rule out ARM64.
4. **Easy to build on.** One game is one TOML file plus whatever hooks you want to write in C++.

## No game code, ever

Neither this repository nor anything built from it contains code or data from any game. A port ships the translator and a
compiler, and builds the game on the player's own machine from the player's own disc.

## How it works

| Part | What it does |
| --- | --- |
| `translator/` | `dukebox-translate`: finds the functions in an XBE, works out jump tables, and writes C |
| `runtime/` | Guest memory, threads and interrupts, the Xbox kernel's exports, disc images and the hard disk |
| `gpu/` | NV2A: push buffer, register combiners, vertex programs, on Vulkan *(in progress)* |
| `audio/` | MCPX audio voices *(planned)* |
| `frontend/` | Launcher, in-game menu, input *(planned)* |
| `tools/boot` | `dukebox-boot`: runs a translated game with no window, for bringing up a new one |

## Building

Needs CMake 3.24+, Ninja and a C++20 compiler.

```sh
cmake -S . -B build -G Ninja && cmake --build build
build/translator/dukebox-translate game.xbe --info
```

## Licence

GPL-2.0. The graphics and audio parts draw on [xemu](https://xemu.app)'s research and code (GPL-2.0 and LGPL-2.0+).
Dukebox is not affiliated with Microsoft. Xbox is a trademark of Microsoft.
