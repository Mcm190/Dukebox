// Native sound: the Xbox's DirectSound calls, mixed here and played through SDL.
#pragma once
#include <atomic>
#include <string>
#include <vector>

#include "dukebox/runtime.h"

namespace duke::audio {

struct Settings {
    std::atomic<float> volume{1};   // 0 to 1
    std::atomic<float> music{1};    // on top of that, for music and films: 1 as the game plays them, more is louder
    std::atomic<bool> muted{false};
    std::atomic<bool> reverb{true};
    std::atomic<bool> soft_clip{true};  // round off what is too loud instead of cutting it
};
extern Settings settings;

// Replaces the library's functions and opens the sound device. Without a device the mixer still runs in real time, so
// that a game waiting for a sound to end carries on.
bool start(std::string* error);
void shutdown();
// Everything played since the call, for tests: interleaved stereo at 48 kHz.
void record(std::vector<float>* into);

struct Stats { u32 buffers, playing; float peak; };
Stats stats();
std::string describe();  // the buffers, a line each

}  // namespace duke::audio
