// dukebox-boot: runs a translated game library with nothing around it. For bringing up a new game.
//   dukebox-boot GAME_LIBRARY DISC XBE_NAME [--trace] [--seconds N] [--fast] [--window] [--scale N] [--shots DIR EVERY] [--validate] [--wide] [--shape W/H] [--edges] [--between] [--cache DIR] [--size WxH] [--watch ADDRESS]... [--control FIFO]
// Commands in the FIFO, one per line:
//   press CONTROL [FRAMES]      hold a control (for example A, Start, Right trigger, Left stick left)
//   shot FILE                   save the picture as a PNG
//   window FILE                 the same of the whole window
//   draws FILE                  describe every draw of the next frame
//   peek ADDRESS [WORDS]        print memory      poke ADDRESS WORD        change it
//   find WORD                   list where a word is in memory
//   quit
#include <dlfcn.h>
#include <SDL3/SDL.h>
#include <dukebox/audio.h>
#include <dukebox/gpu.h>
#include <dukebox/input.h>
#include <dukebox/runtime.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <sstream>
#include <thread>

// What the control channel holds down, as the last frame it is held in.
static std::atomic<u64> held[duke::input::kControls];

static void press(int player, duke::input::Pad* p) {
    using namespace duke::input;
    if (player) return;
    const u64 now = duke::gpu::stats().frames;
    auto on = [&](Control c) { return held[c].load() > now; };
    for (int i = Up; i <= R3; i++) if (on(Control(i))) p->buttons |= u16(1u << i);
    for (int i = A; i <= RT; i++) if (on(Control(i))) p->analog[i - A] = 255;
    auto axis = [&](Control low, Control high, s16* v) { if (on(low)) *v = -32768; if (on(high)) *v = 32767; };
    axis(LStickLeft, LStickRight, &p->lx); axis(LStickDown, LStickUp, &p->ly);
    axis(RStickLeft, RStickRight, &p->rx); axis(RStickDown, RStickUp, &p->ry);
}

static void control(const std::string& path) {
    for (;;) {
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);) {
            std::istringstream w(line);
            std::string what, a;
            u32 b = 0;
            w >> what >> a;
            const u32 at = u32(std::strtoul(a.c_str(), nullptr, 16));
            if (what == "quit") { duke::gpu::shutdown(); std::_Exit(0); }
            if (what == "press") {
                b = 8;  // names have spaces: a last word that is a number is the time
                for (std::string more; w >> more;) if (isdigit(u8(more[0]))) b = u32(std::atoi(more.c_str())); else a += " " + more;
                for (int i = 0; i < duke::input::kControls; i++)
                    if (a == duke::input::name(duke::input::Control(i))) held[i] = duke::gpu::stats().frames + b;
            } else if (what == "shot") {
                duke::gpu::Image m;
                if (duke::gpu::capture(&m)) duke::gpu::write_png(a + ".part", m), std::rename((a + ".part").c_str(), a.c_str());
            } else if (what == "window") {
                duke::gpu::Image m;
                if (duke::gpu::capture(&m, duke::gpu::Capture::Window)) duke::gpu::write_png(a, m);
            } else if (what == "explain") {
                duke::gpu::settings.explain = true;
            } else if (what == "blend") {  // an in-between picture and the one after it
                duke::gpu::Image m, n;
                if (duke::gpu::capture(&m, duke::gpu::Capture::InBetween) && duke::gpu::capture(&n)) duke::gpu::write_png(a + "a.png", m), duke::gpu::write_png(a + "b.png", n);
            } else if (what == "draws") {
                duke::gpu::dump_draws(a);
            } else if (what == "peek") {
                if (!(w >> b)) b = 1;
                std::string o;
                char t[32];
                for (u32 i = 0; i < b; i++) { std::snprintf(t, sizeof t, " %08X(%g)", duke::r32(at + 4 * i), double(duke::rd<float>(at + 4 * i))); o += t; }
                duke::log("%X:%s", at, o.c_str());
            } else if (what == "poke") {
                if (w >> std::hex >> b) duke::w32(at, b);
            } else if (what == "find") {
                for (u32 i = 0x10000, n = 0; i < duke::kRam && n < 40; i += 4) if (duke::r32(i) == at) duke::log("found at %X", i), n++;
            }
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    int seconds = 10, every = 60, width = 1280, height = 960;
    bool windowed = false;
    std::string shots, fifo;
    std::vector<u32> watch;
    for (int i = 4; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--trace") duke::trace_kernel = true;
        if (a == "--fast") duke::fast_clock = true;
        if (a == "--seconds") seconds = std::atoi(argv[++i]);
        if (a == "--watch") watch.push_back(u32(std::strtoul(argv[++i], nullptr, 16)));
        if (a == "--control") fifo = argv[++i];
        if (a == "--window") windowed = true;
        if (a == "--validate") duke::gpu::settings.validation = true;
        if (a == "--scale") duke::gpu::settings.render_scale = float(std::atof(argv[++i]));
        if (a == "--wide") duke::gpu::settings.expanded = true;
        if (a == "--shape") duke::gpu::settings.expanded = true, duke::gpu::settings.shape = float(std::atof(argv[++i]));
        if (a == "--edges") duke::gpu::settings.hud_edges = true;
        if (a == "--between") duke::gpu::settings.in_between = 2;
        if (a == "--cache") duke::gpu::settings.cache_dir = argv[++i];
        if (a == "--size") std::sscanf(argv[++i], "%dx%d", &width, &height);
        if (a == "--shots") { shots = argv[++i]; every = std::atoi(argv[++i]); }
    }
    void* lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) { duke::log("%s", dlerror()); return 1; }
    auto entry = reinterpret_cast<DukeGameEntry>(dlsym(lib, "duke_game"));
    std::string e;
    if (!duke::memory_init(&e)) { duke::log("%s", e.c_str()); return 1; }
    auto disc = duke::open_disc(argv[2], &e);
    std::vector<u8> xbe;
    if (!disc || !disc->read_file(argv[3], &xbe)) { duke::log("%s", e.c_str()); return 1; }
    duke::set_disc(std::move(disc));
    duke::set_hdd("hdd");
    duke::Program p;
    if (e = duke::load_xbe(xbe, &p); !e.empty()) { duke::log("%s", e.c_str()); return 1; }
    duke::bind_game(entry());
    duke::log("%s (%08X), entry %08X", p.title.c_str(), p.title_id, p.entry);
    SDL_Window* window = nullptr;
    if (windowed) {
        SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        window = SDL_CreateWindow(p.title.c_str(), width, height, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    }
    if (!duke::gpu::start(window, &e) || !duke::gpu::install_d3d8(&e) || !duke::audio::start(&e) || !duke::input::start(&e)) { duke::log("%s", e.c_str()); return 1; }
    std::thread([&] { duke::run(p); duke::log("ended"); std::_Exit(0); }).detach();
    if (!fifo.empty()) { duke::input::filter = press; std::thread(control, fifo).detach(); }
    if (!shots.empty()) std::thread([&] {
        for (u64 last = 0;; std::this_thread::sleep_for(std::chrono::milliseconds(2))) {
            const u64 n = duke::gpu::stats().frames;
            if (n / u64(every) == last / u64(every)) continue;
            last = n;
            duke::gpu::Image m;
            char name[32];
            std::snprintf(name, sizeof name, "/%06llu.png", (unsigned long long)n);
            if (duke::gpu::capture(&m)) duke::gpu::write_png(shots + name, m);
        }
    }).detach();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    u64 shown = 0, pictures = 0;
    auto second = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < until) {
        if (std::chrono::steady_clock::now() - second > std::chrono::seconds(1)) {
            second += std::chrono::seconds(1);
            const auto t = duke::gpu::stats();
            duke::log("%llu + %llu frames/s, frame %llu: %u draws, %u vertices, %.2f + %.2f ms, %.0f%% blended, %u MB", (unsigned long long)(t.frames - shown), (unsigned long long)(t.pictures - pictures - (t.frames - shown)), (unsigned long long)t.frames, t.draws, t.vertices, t.cpu_ms, t.gpu_ms, double(t.blended) * 100, duke::pages_used() >> 20);
            shown = t.frames;
            pictures = t.pictures;
            std::string w;
            for (u32 at : watch) {
                char b[64];
                std::snprintf(b, sizeof b, "  %X: %08X %g", at, duke::r32(at), double(duke::rd<float>(at)));
                w += b;
            }
            if (!w.empty()) duke::log("%s", w.c_str());
        }
        SDL_Event ev;
        while (window && SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_QUIT) std::_Exit(0);
            duke::input::event(ev);
        }
        duke::input::update();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto st = duke::gpu::stats();
    duke::log("time is up: %llu frames, last with %u draws, %u vertices; %u textures, %u pipelines; %.2f ms to record, %.2f ms on the card", (unsigned long long)st.frames, st.draws, st.vertices, st.textures, st.pipelines, st.cpu_ms, st.gpu_ms);
    const auto as = duke::audio::stats();
    duke::log("sound: %u buffers, %u playing, peak %.3f", as.buffers, as.playing, as.peak);
    duke::fatal("stopped here");
}
