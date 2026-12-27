// The program a port is: settings, launcher, building the game code, the game's window and its main loop.
//
//   PROGRAM                      the launcher, then the game
//   PROGRAM --no-launcher        straight into the game with the disc chosen before
//   PROGRAM --rom FILE           with this disc
//   PROGRAM --prepare --rom FILE check the disc and build the game code without a window, then exit
//                                (prints "progress <0-1> <text>"; for launchers such as RecompLauncher)
//   --data DIR                   settings, saves and the built game code in DIR instead of the user's folder
//   --window / --fullscreen      this time only; --size 2560x1440: the window, in pixels
//   --library FILE               game code built elsewhere (development)
//   --pictures DIR               the launcher's screens as PNG files, without a window (development)
//   --control FILE               commands from a script, see control.cpp (development)
// Exit codes: 0 fine, 1 failed, 2 wrong disc, 5 the game stopped with an error.
#include <SDL3/SDL.h>
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#include <dukebox/app.h>
#include <dukebox/audio.h>
#include <dukebox/gpu.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#endif

#include "builder.h"
#include "launcher.h"
#include "options.h"
#include "overlay.h"
#include "paths.h"
#include "ui.h"

namespace duke::app {
namespace fs = std::filesystem;
namespace {

struct Args {
    std::vector<std::string> all;
    bool flag(const std::string& f) const { return std::find(all.begin(), all.end(), f) != all.end(); }
    std::string value(const std::string& f) const {
        for (size_t i = 0; i < all.size(); i++) {
            if (all[i] == f && i + 1 < all.size()) return all[i + 1];
            if (all[i].rfind(f + "=", 0) == 0) return all[i].substr(f.size() + 1);
        }
        return {};
    }
};

fs::path default_data(const PortInfo& port) {
#ifdef _WIN32
    const wchar_t* base = _wgetenv(L"APPDATA");
    return fs::path(base ? base : L".") / "Dukebox" / port.id;
#else
    if (const char* x = std::getenv("XDG_CONFIG_HOME"); x && *x) return fs::path(x) / "dukebox" / port.id;
    const char* home = std::getenv("HOME");
    return fs::path(home ? home : ".") / ".config" / "dukebox" / port.id;
#endif
}

[[noreturn]] void leave(int code) {  // guest threads are in the middle of things: no destructors
    std::fflush(nullptr);
    std::_Exit(code);
}

void apply(const Settings& s, const PortInfo& port) {
    const float shape = shape_wanted(s);
    gpu::settings.expanded = port.widescreen && (shape <= 0 || shape > 4.0f / 3 + 0.01f);
    gpu::settings.shape = shape > 0 ? shape : 0;
    gpu::settings.hud_edges = port.hud_edges && s.get("hud_layout", "center") == "edges";
    const std::string fps = s.get("fps", "auto");
    gpu::settings.in_between = fps == "120" ? 2 : fps == "60" ? 0 : 1;
    gpu::settings.vsync = s.get_bool("vsync", true);
    gpu::settings.smooth_art = s.get("flat_art", "smooth") != "original";
    gpu::settings.anisotropy = s.get("filtering", "16") == "original" ? 1 : 16;
    audio::settings.volume = float(volume_of(s, "volume", 100, 0, 100)) / 100;
    audio::settings.music = float(volume_of(s, "music", port.music_volume, 0, 300)) / 100;
    audio::settings.reverb = s.get_bool("reverb", true);
    const std::string speakers = s.get("speakers", "auto");
    audio::settings.speakers = speakers == "5.1" ? 6 : speakers == "stereo" ? 2 : 0;
    audio::settings.soft_clip = s.get("clip", "soft") != "hard";
    input::settings.rumble = float(volume_of(s, "rumble", 100, 0, 100)) / 100;
    const std::string mouse = s.get("mouse", "off");
    input::settings.mouse = mouse == "steer" && port.mouse_steering ? input::Settings::Steer : mouse == "look" ? input::Settings::Look : input::Settings::Off;
    input::settings.mouse_speed = float(volume_of(s, "mouse_speed", 100, 10, 200)) / 100;
    input::settings.deadzone = float(volume_of(s, "deadzone", 12, 0, 40)) / 100;
    if (port.apply) port.apply(s);
}

// The setting `resolution`: so many lines, or as many as the picture has in the window.
void match_window(SDL_Window* w, const Settings& s) {
    float lines = float(lines_wanted(s));
    if (lines <= 0) {
        int ww = 0, wh = 0;
        SDL_GetWindowSizeInPixels(w, &ww, &wh);
        const float shape = !gpu::settings.expanded ? 4.0f / 3 : gpu::settings.shape > 0 ? gpu::settings.shape.load() : 0;
        lines = shape > 0 ? std::min(float(wh), float(ww) / shape) : float(wh);
    }
    gpu::settings.render_scale = std::clamp(lines, 240.0f, 5760.0f) / 480;
}

// The console shows 59.94 frames a second. A display within half a percent of that, or of a multiple, sets the pace.
void match_display(SDL_Window* w, const Settings& s) {
    constexpr double kConsole = 60000.0 / 1001;
    u64 period = 16683333;
    const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w));
    if (m && s.get("frame_timing", "display") != "exact") {
        const double hz = m->refresh_rate_denominator ? double(m->refresh_rate_numerator) / m->refresh_rate_denominator : double(m->refresh_rate);
        for (int n = 1; n <= 4; n++)
            if (std::abs(hz / n / kConsole - 1) < 0.005) period = u64(std::llround(1e9 * n / hz));
    }
    gpu::set_frame_period(period);
}

// Frame rate and speed in the corner, in SDL's built-in letters.
struct Counter {
    u64 at = 0, frames = 0, pictures = 0;
    bool shown = false;
    void tick(SDL_Window* w, bool on) {
        if (!on) { if (shown) gpu::set_overlay(1, {}, 0, 0); shown = false; at = 0; return; }
        const u64 now = SDL_GetTicksNS();
        if (at && now - at < 500000000) return;
        const auto s = gpu::stats();
        const double t = double(now - at) * 1e-9;
        if (at) {
            char line[64];
            std::snprintf(line, sizeof line, "%.0f fps  %.0f%%", double(s.pictures - pictures) / t, double(s.frames - frames) / t * 1001 / 600);  // the console's 59.94 steps a second are 100 %
            int ww = 0, wh = 0;
            SDL_GetWindowSizeInPixels(w, &ww, &wh);
            draw(line, std::max(1, int(std::lround(wh / 480.0))));
        }
        at = now; frames = s.frames; pictures = s.pictures;
    }
    void draw(const char* text, int scale) {
        const int n = int(std::strlen(text)), w = (n * 8 + 8) * scale, h = 14 * scale;
        SDL_Surface* surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ABGR8888);
        SDL_Renderer* r = surface ? SDL_CreateSoftwareRenderer(surface) : nullptr;
        if (r) {
            SDL_SetRenderDrawColor(r, 0, 0, 0, 160);
            SDL_RenderClear(r);
            SDL_SetRenderScale(r, float(scale), float(scale));
            SDL_SetRenderDrawColor(r, 255, 255, 255, 255);
            SDL_RenderDebugText(r, 4, 3, text);
            SDL_RenderPresent(r);
            std::vector<u32> px(size_t(w) * size_t(h));
            for (int y = 0; y < h; y++) std::memcpy(&px[size_t(y) * size_t(w)], static_cast<u8*>(surface->pixels) + y * surface->pitch, size_t(w) * 4);
            gpu::set_overlay(1, std::move(px), w, h, 8 * scale, 8 * scale);
            shown = true;
        }
        SDL_DestroyRenderer(r);
        SDL_DestroySurface(surface);
    }
};

// What earlier sessions drew with is all to be compiled again after a change of the graphics driver. The game waits for
// that behind a picture of how far it is. False: the window was closed.
bool prepare_graphics(SDL_Window* window, const PortInfo& port, const fs::path& program_dir) {
    const u64 start = SDL_GetTicks();
    Ui ui;
    bool ready = false, skip = false, shown = false;
    for (gpu::Preparing p = gpu::preparing(); p.done < p.total && !skip; p = gpu::preparing()) {
        for (SDL_Event e; SDL_PollEvent(&e);) {
            if (e.type == SDL_EVENT_QUIT) return false;
            if ((e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) || e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) skip = shown;
            if (e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED) input::event(e);
        }
        if (SDL_GetTicks() - start > 400) {  // when all is there from the last time, nothing is to be seen
            if (!ready) {
                std::string e;
                ui.theme.load(str(program_dir / "ui" / "theme.toml"));
                if (!ui.canvas.load_fonts(str(program_dir / "ui" / "fonts"), &e)) log("%s", e.c_str());
                ready = true;
            }
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window, &w, &h);
            if (w > 0 && h > 0) {
                Canvas& c = ui.canvas;
                const Theme& t = ui.theme;
                c.begin(w, h, std::max(0.5f, float(h) / 720));
                c.fill({0, 0, 0, 1});
                const Box bar{c.width() / 2 - 210, c.height() / 2 - 3, 420, 6};
                c.centred({0, bar.y - 62, c.width(), 40}, "Preparing the graphics", 22, {1, 1, 1}, Weight::Bold);
                c.box(bar, {1, 1, 1, 0.2f}, 3);
                c.box({bar.x, bar.y, std::max(6.0f, bar.w * float(p.done) / float(p.total)), bar.h}, t.accent, 3);
                c.centred({0, bar.y + 22, c.width(), 24}, "Only on the first start and after a change of the graphics driver. It keeps the game from stuttering later.", 14, {1, 1, 1, 0.7f});
                c.centred({0, bar.y + 50, c.width(), 24}, "Press any button to start now", 14, {1, 1, 1, 0.45f});
                gpu::set_overlay(0, c.pixels(), w, h);
                gpu::show_overlays();
                shown = true;
            }
        }
        SDL_Delay(30);
    }
    if (!shown) return true;
    log("graphics: prepared in %.1f s%s", double(SDL_GetTicks() - start) / 1000, skip ? ", not all of it" : "");
    gpu::set_overlay(0, {}, 0, 0);
    if (!skip) gpu::save_materials();
    return true;
}

int run_game(const Args& args, const PortInfo& port, Settings& settings, const fs::path& program_dir, const fs::path& data, const fs::path& library, const GameInfo& info, const std::string& image) {
    auto failed = [&](const std::string& why) {
        log("%s", why.c_str());
        if (!SDL_WasInit(SDL_INIT_VIDEO)) SDL_Init(SDL_INIT_VIDEO);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, port.title, why.c_str(), nullptr);
        return 1;
    };
    std::string e;
    const DukeGameEntry entry = load_game_library(library, &e);
    if (!entry) return failed("The game code can't be loaded (" + e + ").\n" + str(library));
    if (!memory_init(&e)) return failed(e);
    const Found found = look_at_disc(image, info);
    if (found.kind == Found::Unreadable) return failed("The disc image can't be read: " + found.why + ".\n" + image);
    if (found.kind != Found::Right) { failed(std::string("That is a different game or release. This needs ") + port.disc_name + "."); return 2; }
    auto disc = open_disc(image, &e);
    std::vector<std::string> mods, replaced;
    for (const Mod& m : find_mods(data / "mods", settings)) if (m.on) mods.push_back(str(data / "mods" / path_of(m.name)));
    if (!mods.empty()) {
        disc = add_mods(std::move(disc), mods, &replaced);
        log("mods: %zu folders, %zu files", mods.size(), replaced.size());
    }
    set_disc(std::move(disc));
    set_hdd(str(data / "hdd"));
    Program p;
    if (e = load_xbe(found.program, &p); !e.empty()) return failed(e);
    bind_game(entry());

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) return failed(SDL_GetError());
    const bool full = !args.flag("--window") && (args.flag("--fullscreen") || settings.get_bool("fullscreen", false));
    int w = settings.get_int("window_w", 1280), h = settings.get_int("window_h", 720);
    if (const std::string size = args.value("--size"); !size.empty()) std::sscanf(size.c_str(), "%dx%d", &w, &h);
    const bool sized = !args.value("--size").empty() && !full;  // in pixels, whatever the desktop's scale
    SDL_Window* window = SDL_CreateWindow(port.window, std::max(w, 320), std::max(h, 240), SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | (full ? SDL_WINDOW_FULLSCREEN : 0));
    if (!window) return failed(std::string("No window: ") + SDL_GetError());
    set_icon(window, port);
    gpu::settings.present_d3d12 = settings.get("present_with") == "d3d12";
    gpu::settings.validation = args.flag("--validate");
    gpu::settings.cache_dir = str(data / "cache");
    std::error_code ec;
    fs::create_directories(data / "cache", ec);
    gpu::settings.texture_dir = settings.get_bool("texture_pack", false) ? str(data / "textures") : "";
    gpu::settings.texture_dump = settings.get_bool("dump_textures", false) ? str(data / "texture_dump") : "";
    apply(settings, port);
    if (sized) SDL_SetWindowSize(window, int(std::lround(w / SDL_GetWindowPixelDensity(window))), int(std::lround(h / SDL_GetWindowPixelDensity(window))));
    match_window(window, settings);
    if (!gpu::start(window, &e) || !gpu::install_d3d8(&e) || !audio::start(&e) || !input::start(&e)) return failed(e);
    input::set_bindings(load_controls(port, data));
    match_display(window, settings);
    on_fatal = [&](const std::string& why) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, port.title, (why + "\n\nThe log is " + str(data / "log.txt")).c_str(), nullptr);
    };
    if (port.start) port.start(settings);

    std::atomic<bool> quit{false};
    bool full_wanted = settings.get_bool("fullscreen", false);
    Overlay overlay(settings, port, program_dir, data, {
        [&] {
            apply(settings, port);
            match_window(window, settings);
            match_display(window, settings);
            if (const bool f = settings.get_bool("fullscreen", false); f != full_wanted) SDL_SetWindowFullscreen(window, full_wanted = f);
            settings.save();
        },
        [&] { input::set_bindings(load_controls(port, data)); },
        [&] { quit = true; }});
    if (!prepare_graphics(window, port, program_dir)) { gpu::shutdown(); leave(0); }
    Counter counter;
    std::thread([&] { run(p); log("the game ended"); quit = true; }).detach();

    u64 moved = 0, resized = 0, kept = SDL_GetTicks();
    bool cursor = true;
    while (!quit) {
        // Woken by events, and often enough for the mouse and controllers to feel immediate.
        SDL_Event ev;
        bool any = SDL_WaitEventTimeout(&ev, 2);
        for (; any; any = SDL_PollEvent(&ev)) {
            switch (ev.type) {
            case SDL_EVENT_QUIT: quit = true; continue;
            case SDL_EVENT_KEY_DOWN:
                if ((ev.key.key == SDLK_RETURN && (ev.key.mod & SDL_KMOD_ALT)) || ev.key.key == SDLK_F11) {
                    if (!ev.key.repeat) SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
                    continue;
                }
                break;
            case SDL_EVENT_MOUSE_MOTION: moved = SDL_GetTicks(); break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: resized = SDL_GetTicks(); break;
            case SDL_EVENT_WINDOW_RESIZED:
                if (!sized && !(SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED))) { settings.set("window_w", std::to_string(ev.window.data1)); settings.set("window_h", std::to_string(ev.window.data2)); }
                break;
            case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED: match_display(window, settings); break;
            default: break;
            }
            if (!overlay.event(ev)) input::event(ev);
            else if (ev.type == SDL_EVENT_GAMEPAD_ADDED || ev.type == SDL_EVENT_GAMEPAD_REMOVED) input::event(ev);
        }
        if (resized && SDL_GetTicks() - resized > 150) { resized = 0; match_window(window, settings); }  // once it has settled
        if (SDL_GetTicks() - kept > 60000) { kept = SDL_GetTicks(); gpu::save_materials(); }  // should the game not end as it should
        input::update();
        overlay.update(window);
        counter.tick(window, settings.get_bool("show_fps", false));
        // The mouse belongs to the game while it steers; otherwise it hides when left alone.
        const bool grab = input::settings.mouse != input::Settings::Off && !overlay.is_open() && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
        if (grab != SDL_GetWindowRelativeMouseMode(window)) SDL_SetWindowRelativeMouseMode(window, grab);
        const bool show = overlay.is_open() || SDL_GetTicks() - moved < 2000;
        if (show != cursor) { cursor = show; if (show) SDL_ShowCursor(); else SDL_HideCursor(); }
    }
    settings.save();
    input::settings.blocked = true;
    stop();
    audio::shutdown();
    gpu::shutdown();
    leave(0);
}

}  // namespace

int main(int argc, char** argv, const PortInfo& port) {
    Args args;
#ifdef _WIN32
    // The command line as Unicode; `argv` has lost what the system's code page lacks.
    if (int n = 0; wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        for (int i = 1; i < n; i++) args.all.push_back(str(fs::path(w[i])));
        LocalFree(w);
    }
#else
    for (int i = 1; i < argc; i++) args.all.push_back(argv[i]);
#endif
    SDL_SetMainReady();
    if (args.flag("--version")) { std::printf("%s %s\n", port.title, port.version); return 0; }
    const char* base = SDL_GetBasePath();
    const fs::path program = path_of(base ? base : "./");
    const std::string data_arg = args.value("--data");
    const fs::path data = fs::absolute(data_arg.empty() ? default_data(port) : path_of(data_arg));
    std::error_code ec;
    fs::create_directories(data, ec);
    log_to(str(data / "log.txt"));
    log("%s %s", port.title, port.version);
    Settings settings;
    settings.open(str(data / "settings.ini"));
    const GameInfo info = load_game_info(program / (std::string(port.id) + ".toml"));
    const Builder builder(port, program, data);
    const std::string library = args.value("--library");
    std::string rom = args.value("--rom");

    if (args.flag("--prepare")) {
        auto wrong = [](const std::string& why) { std::printf("wrong-input game %s\n", why.c_str()); std::fflush(stdout); return 2; };
        auto say = [](float f, const std::string& t) { std::printf("progress %.3f %s\n", double(f), t.c_str()); std::fflush(stdout); };
        if (rom.empty()) rom = settings.get("disc");
        if (rom.empty()) return wrong("No disc image was given.");
        if (!info.error.empty()) { std::printf("%s\n", info.error.c_str()); return 1; }
        say(0, "Checking your disc");
        rom = str(fs::absolute(path_of(rom)));
        const Found c = look_at_disc(rom, info);
        if (c.kind == Found::Unreadable) return wrong("That disc image can't be read. Use an .iso of your disc, or a folder with its files.");
        if (c.kind != Found::Right) return wrong(std::string("That's a different game or release. This needs ") + port.disc_name + ".");
        settings.set("disc", rom);
        settings.save();
        if (!builder.up_to_date()) {
            BuildProgress p;
            std::thread t([&] { builder.build(rom, p); });
            for (float last = -1; !p.finished; std::this_thread::sleep_for(std::chrono::milliseconds(100)))
                if (p.fraction - last >= 0.005f) say(last = p.fraction, p.text());
            t.join();
            if (!p.error.empty()) { std::printf("%s\n", p.error.c_str()); return 1; }
        }
        say(1, "Ready");
        return 0;
    }

    if (!rom.empty()) settings.set("disc", str(fs::absolute(path_of(rom))));
    if (const std::string file = args.value("--control"); !file.empty()) control(file);
    LaunchOptions o;
    o.width = std::max(640, settings.get_int("window_w", 1280));
    o.height = std::max(480, settings.get_int("window_h", 720));
    if (const std::string size = args.value("--size"); !size.empty()) o.in_pixels = std::sscanf(size.c_str(), "%dx%d", &o.width, &o.height) == 2;
    o.fullscreen = !args.flag("--window") && (args.flag("--fullscreen") || settings.get_bool("fullscreen", false));
    o.code_is_elsewhere = !library.empty();
    std::string e;
    if (const std::string folder = args.value("--pictures"); !folder.empty()) {
        if (picture_launcher(settings, port, program, data, o, path_of(folder), &e)) return 0;
        log("%s", e.c_str());
        return 1;
    }
    o.straight_on = args.flag("--no-launcher") && !settings.get("disc").empty();
    if (!o.straight_on || !(o.code_is_elsewhere || builder.up_to_date()))
        switch (run_launcher(settings, port, info, builder, program, data, o, &e)) {
        case Launched::Quit: return 0;
        case Launched::Start: break;
        case Launched::Failed:
            log("launcher: %s", e.c_str());
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, port.title, e.c_str(), nullptr);
            return 1;
        }
    return run_game(args, port, settings, program, data, library.empty() ? builder.library() : path_of(library), info, settings.get("disc"));
}

}  // namespace duke::app
