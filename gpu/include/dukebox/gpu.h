// Native graphics. The game's calls into its Direct3D library are answered here: each frame becomes a list of draws
// that a render thread hands to Vulkan. There is no emulated graphics chip and no command stream underneath.
#pragma once
#include <dukebox/runtime.h>

#include <functional>
#include <string>

struct SDL_Window;

namespace duke::gpu {

struct Settings {
    float render_scale = 1.0f;     // internal resolution, as a multiple of the console's
    bool vsync = true;
    int anisotropy = 16;           // 1: as the game asks
    bool validation = false;       // Vulkan's validation layer
    std::string cache_dir;         // pipeline cache; empty: none
};
extern Settings settings;

// Creates the Vulkan device, and a swapchain when there is a window (nullptr: render without showing anything).
bool start(SDL_Window* window, std::string* error);
void shutdown();
// Replaces the game's Direct3D library. Call after bind_game() and before run().
bool install_d3d8(std::string* error);

struct Image { int width = 0, height = 0; std::vector<u8> rgba; };
// The next finished frame, as the player would see it without the window's borders.
bool capture(Image* out);
bool write_png(const std::string& path, const Image& image);

// Writes what the game draws in its next frame to a text file, a paragraph per draw.
void dump_draws(const std::string& path);

struct Stats { u64 frames; u32 draws, vertices, textures, pipelines; float cpu_ms, gpu_ms; };
Stats stats();
// Runs on the guest thread each time the game shows a frame.
extern std::function<void(DukeCtx*, u64 frame)> on_frame;

}  // namespace duke::gpu
