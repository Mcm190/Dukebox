// Native graphics. The game's calls into its Direct3D library are answered here: each frame becomes a list of draws
// that a render thread hands to Vulkan. There is no emulated graphics chip and no command stream underneath.
#pragma once
#include <dukebox/runtime.h>

#include <atomic>
#include <functional>
#include <string>

struct SDL_Window;

namespace duke::gpu {

struct Settings {  // everything but `validation` and `cache_dir` may change while a game runs
    std::atomic<float> render_scale{1};     // internal resolution, as a multiple of the console's
    std::atomic<bool> vsync{true};
    std::atomic<int> anisotropy{16};        // 1: as the game asks
    std::atomic<bool> smooth_art{true};     // round off flat pictures and letters when they are drawn larger than the console did
    std::atomic<bool> expanded{false};      // widen the view to the window's shape instead of showing 4:3
    std::atomic<float> widest{32.0f / 9};   // as far as that goes
    std::atomic<float> shape{0};            // a fixed width / height instead of the window's, 0: the window's
    std::atomic<bool> hud_edges{false};     // things placed left or right go to the edges of a widened picture
    std::atomic<int> in_between{0};         // a picture between every two of the game's: 0 never, 1 on displays over 100 Hz, 2 always
    float jump = 2;                         // in the game's units: movement in one frame below this is never a cut
    std::atomic<bool> explain{false};       // log what the next in-between picture could not blend
    bool validation = false;                // Vulkan's validation layer
    std::string texture_dir, texture_dump;  // a texture pack's folder; where to write the game's own textures
    bool present_d3d12 = false;             // Windows: show the pictures through Direct3D 12; Vulkan again if it can't
    std::string cache_dir;                  // for what makes the next start smoother; empty: nothing is kept
};
extern Settings settings;
extern std::atomic<float> picture_shape;    // width / height of the picture now, for a game's own visibility tests

// Creates the Vulkan device, and a swapchain when there is a window (nullptr: render without showing anything).
bool start(SDL_Window* window, std::string* error);
void shutdown();
// Replaces the game's Direct3D library. Call after bind_game() and before run().
bool install_d3d8(std::string* error);

// Making the materials that earlier sessions used is quick, unless the graphics driver has changed. Then it takes the whole
// processor for a while: better before the game runs than while it does.
struct Preparing { u32 done, total; };
Preparing preparing();
void show_overlays();     // a picture of nothing but the overlays, while the game does not run yet
void save_materials();    // for the next start, when there are new ones; shutdown() does it too

const char* shown_with();  // "Vulkan" or "Direct3D 12"

struct Image { int width = 0, height = 0; std::vector<u8> rgba; };
// The next finished frame.
enum class Capture { Picture, Window, InBetween };  // Window: as it is there, menus included; InBetween: the next blended picture
bool capture(Image* out, Capture what = Capture::Picture);
bool write_png(const std::string& path, const Image& image);

// How long the console's frame lasts: 16683333 ns, unless the display is nearly as fast and should set the pace.
void set_frame_period(u64 ns);
u64 frame_period();

// Writes what the game draws in its next frame to a text file, a paragraph per draw.
void dump_draws(const std::string& path);

// Images over the picture, in the window's pixels: premultiplied RGBA, red in the low byte. w = 0 takes one away.
constexpr int kOverlays = 2;
void set_overlay(int slot, std::vector<u32> pixels, int w, int h, int x = 0, int y = 0);

// Where the draws that follow sit on a widened picture (guest thread; -1: worked out from the draw).
enum Place { kPlaceCentre, kPlaceLeft, kPlaceRight, kPlaceStretch };
extern int hud_place;
// The same for draws given in pixels, by where they are on the console's screen; null, or -1 as its answer: worked out.
extern int (*hud_place_box)(float left, float top, float right, float bottom);

struct Stats { u64 frames, pictures; u32 draws, vertices, textures, pipelines; float cpu_ms, gpu_ms, blended; };  // blended: the share of moving things found in the frame before
Stats stats();
// Runs on the guest thread each time the game shows a frame.
extern std::function<void(DukeCtx*, u64 frame)> on_frame;

}  // namespace duke::gpu
