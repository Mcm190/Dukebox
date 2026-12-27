// A FIFO of commands for driving a running game from a script: PROGRAM --control FILE, a pipe or a plain
// file that lines are added to.
//   press CONTROL [FRAMES]      hold a control (for example A, Start, Right trigger, Left stick left)
//   key NAME / pad NAME         a key or a controller button for the program itself, its menu for example: key Down,
//                               key Return, pad a, pad dpdown; "pad leftstick rightstick" presses both at once
//   shot FILE / window FILE     save the picture / the whole window as a PNG
//   blend NAME                  an in-between picture and the one after it, as NAMEa.png and NAMEb.png
//   draws FILE                  describe every draw of the next frame
//   voices                      list the sound buffers
//   record SECONDS FILE         save what is played from now on as a WAV file
//   explain                     log what the next in-between picture could not blend
//   peek ADDRESS [WORDS]        print memory      poke ADDRESS WORD        change it
//   find WORD                   list where a word is in memory
//   quit
#include <SDL3/SDL.h>
#include <dukebox/app.h>
#include <dukebox/audio.h>
#include <dukebox/gpu.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include "paths.h"

namespace duke::app {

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

static void obey(const std::string& line);

// A pipe, or a file that somebody adds lines to; what is in the file at the start counts too.
static void listen(const std::string& path) {
    std::error_code e;
    const bool file = std::filesystem::is_regular_file(path_of(path), e);
    std::streamoff at = 0;
    for (;;) {
        std::ifstream in(path_of(path), std::ios::binary);
        if (file) in.seekg(at);
        for (std::string line; std::getline(in, line);) {
            if (file && in.eof()) break;  // not all of it is there yet
            at += std::streamoff(line.size()) + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            obey(line);
        }
        if (file) std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
}

static void obey(const std::string& line) {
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
    } else if (what == "key") {
        for (std::string more; w >> more;) a += " " + more;
        for (bool down : {true, false}) {
            SDL_Event e{};
            e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.key = SDL_GetKeyFromName(a.c_str());
            e.key.scancode = SDL_GetScancodeFromKey(e.key.key, nullptr);
            e.key.down = down;
            SDL_PushEvent(&e);
        }
    } else if (what == "pad") {
        std::vector<std::string> names{a};
        for (std::string more; w >> more;) names.push_back(more);
        for (bool down : {true, false})
            for (auto& n : names) {
                SDL_Event e{};
                e.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
                e.gbutton.button = Uint8(SDL_GetGamepadButtonFromString(n.c_str()));
                e.gbutton.down = down;
                SDL_PushEvent(&e);
            }
    } else if (what == "shot") {
        duke::gpu::Image m;
        if (duke::gpu::capture(&m)) duke::gpu::write_png(a + ".part", m), std::rename((a + ".part").c_str(), a.c_str());
    } else if (what == "window") {
        duke::gpu::Image m;
        if (duke::gpu::capture(&m, duke::gpu::Capture::Window)) duke::gpu::write_png(a, m);
    } else if (what == "voices") {
        duke::log("%s", duke::audio::describe().c_str());
    } else if (what == "record") {
        std::string file;
        w >> file;
        static std::atomic<bool> busy{false};
        if (busy.exchange(true)) return;  // one at a time
        std::thread([file, seconds = std::atoi(a.c_str())] {  // so that the game can be driven meanwhile
            std::vector<float> all;
            duke::audio::record(&all);
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            duke::audio::record(nullptr);
            const u32 n = u32(duke::audio::channels()), bytes = u32(all.size() * 4);
            const u32 head[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16, n << 16 | 3, 48000, 48000 * 4 * n, 32 << 16 | 4 * n, 0x61746164, bytes};
            std::ofstream out(path_of(file), std::ios::binary);
            out.write(reinterpret_cast<const char*>(head), sizeof head);
            out.write(reinterpret_cast<const char*>(all.data()), std::streamsize(bytes));
            busy = false;
        }).detach();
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

void control(const std::string& fifo) {
    input::filter = press;
    std::thread(listen, fifo).detach();
}

}  // namespace duke::app
