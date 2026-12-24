# Third-party software

Dukebox itself is original work, GPL-3.0 ([LICENSE](LICENSE)). It uses these libraries. None of their code is in this
repository except toml++; the others are fetched at pinned versions when it is built. Licence texts: [licenses/](licenses).

| Component | What for | Licence |
| --- | --- | --- |
| [Zydis](https://github.com/zyantific/zydis) 4.1.1 | decoding x86 instructions, in the translator | MIT |
| [XbSymbolDatabase](https://github.com/Cxbx-Reloaded/XbSymbolDatabase) | signatures of Microsoft's library functions, in the translator | MIT |
| [toml++](https://github.com/marzer/tomlplusplus) | configuration files | MIT |
| [SDL 3](https://libsdl.org) | windows, controllers, sound output | zlib |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers), [volk](https://github.com/zeux/volk) | Vulkan | Apache-2.0 or MIT, MIT |
| [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) | graphics memory | MIT |
| [xxHash](https://github.com/Cyan4973/xxHash) | names of textures and shaders | BSD-2-Clause |
| [FreeType](https://freetype.org) 2.14.3 | text in the menus | FreeType Licence |
| [Inter](https://rsms.me/inter/) 4.1 | the menus' typeface | SIL OFL 1.1 |
| [zig](https://ziglang.org) 0.17.0 | the C compiler that goes along with a port and builds the game on the player's computer; a separate program | MIT; its LLVM parts Apache-2.0 with LLVM exception |

What the Xbox does was learned from the documentation and open work of its community, above all
[xemu](https://xemu.app), [nxdk](https://github.com/XboxDev/nxdk) and [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded).
No code of theirs is in here, apart from the signature database named above.
