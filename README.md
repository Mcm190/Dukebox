# Dukebox

**Turn original Xbox games into native PC programs.** 

Dukebox is a static recompilation toolchain. It translates a game's x86 code to C ahead of time, compiles that for the
player's own processor, and answers the game's calls into the Xbox's libraries with native code: Direct3D 8 on Vulkan,
DirectSound, controllers, the kernel, the file systems. The result is an ordinary Linux or Windows program.

There is **no emulated CPU, no JIT and no emulated graphics chip** in it.

Named after the Duke, the original Xbox's enormous controller.

> First game: [Crazy Taxi 3 Recompiled](https://github.com/Mcm190/CrazyTaxi3Recomp). Dukebox grows with it: what that game
> needs is there and tested, and other games will ask for things it does not have yet. Interfaces may still change.

## What a port gets

- **A launcher** where players choose their own disc. The game is built from it on their computer, once.
- **A menu over the running game**: both stick buttons (L3 + R3), F1 or Escape. Everything in it counts at once.
- **Any resolution** from 480p to 8K, and **4:3, 16:10, 16:9, 21:9 and 32:9**, or whatever shape the window has. The view
  gets wider, never stretched, and the HUD can stay in the middle or move out to the edges.
- **120 pictures a second** from a 60 Hz game, by moving everything half-way between two frames.
- **Controllers, keyboard and mouse**, all rebindable, with rumble.
- **Texture packs** (PNG) and **file mods**, by dropping them into a folder.
- **Packages** for Linux (AppImage) and Windows (zip), both built on Linux.

A port adds its name, its colours, and hooks for whatever is particular to the game.

## No game code, ever

Neither this repository nor anything built from it contains code or data from any game. A port ships the translator and a
C compiler, and builds the game on the player's computer from the player's disc.

## Parts

Everything here was written for Dukebox. The few libraries it uses are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

| Folder | What it does |
| --- | --- |
| `translator/` | `dukebox-translate`: finds the functions in an XBE, works out its jump tables, recognises Microsoft's library functions, and writes C |
| `runtime/` | The console around the game: memory, threads and interrupts, the kernel's functions, disc images and the hard disk |
| `gpu/` | Direct3D 8 as the Xbox had it, on Vulkan: the game's calls become draws directly, without a command stream in between |
| `audio/` | DirectSound: voices, ADPCM, envelopes, 3D positions, reverb |
| `input/` | Controllers, keyboard and mouse as Xbox gamepads, and rumble |
| `app/` | The player's side: launcher, menu, settings, building the game, main loop |
| `tools/` | `dukebox-boot` for bringing up a new game, downloads for building, packaging |

## Principles

1. **Accuracy.** The game's own code runs, instruction by instruction, with its rounding and its flags. What the translator
   cannot prove it understands stops with a clear message; nothing is skipped silently.
2. **Speed.** An optimising compiler sees the whole game. Registers become local variables, calls become calls, and a
   memory access is a load or a store without checks.
3. **Portability.** The generated code is plain C. What is particular to a system sits in few places.
4. **Easy to build on.** One game is one TOML file and whatever hooks you write in C++.

## Building

CMake 3.24, Ninja, a C++20 compiler, SDL 3 and `glslangValidator`.

```sh
cmake -S . -B build -G Ninja && cmake --build build
build/translator/dukebox-translate default.xbe --config game.toml --info
```

**[Port your own game](docs/porting.md)** goes from a disc to a packaged program.

## Licence

GPL, version 3 ([LICENSE](LICENSE)). A port is linked with Dukebox and so has to be GPL-3 as well; the player's own disc
and what is built from it on their computer are theirs and are never distributed.

Dukebox is not affiliated with Microsoft. Xbox is a trademark of Microsoft.
