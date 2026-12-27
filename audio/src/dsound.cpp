// DirectSound as the Xbox had it. Buffers are voices of a software mixer; samples are read where the game keeps them.
#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "dukebox/audio.h"

namespace duke::audio {

Settings settings;

namespace {
constexpr int kRate = 48000, kBlock = 64;
constexpr float kPi = 3.14159265f;
constexpr int kBins = 32;
enum Bin { FL, FR, FC, LFE, BL, BR, XFL, XFR, XBL, XBR, I3DL2 };
constexpr int kMost = 6, kWet = kMost;  // speakers, numbered like the first bins; the reverb comes after them
using Gains = float[2][kMost + 1];      // per channel of the source
int speakers = 2;                       // or 6

float gain_of(float millibels) { return millibels <= -9600 ? 0.0f : std::pow(10.0f, millibels / 2000.0f); }

struct Vec { float x = 0, y = 0, z = 0; };
float length(Vec v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

struct Envelope { u32 mode = 0, delay = 0, attack = 0, hold = 0, decay = 0, release = 0, sustain = 255; };

struct Voice {
    u32 at = 0, refs = 1;                  // the game's object
    u32 flags = 0;
    // the sound
    u32 data = 0, bytes = 0, owned = 0;
    u32 tag = 1, channels = 1, bits = 16, rate = 22050;
    u32 loop_start = 0, loop_length = 0;   // in bytes, 0: all of it
    float step = 1;                        // source samples per output sample
    // how it is played
    bool playing = false, looping = false, leaving = false;  // leaving: released, the loop is not taken again
    double pos = 0;                        // in samples
    float volume = 0, headroom = 600;
    struct { u32 bin; float volume; } bins[8] = {{FL, 0}, {FR, 0}};
    int bin_count = 2;
    Envelope eg;
    u64 age = 0, released = 0;             // output samples since it began, and since its release
    float at_release = 1;
    // in space
    bool spatial = false;
    u32 mode = 0;
    Vec position, velocity, cone{0, 0, 1};
    float inside = 360, outside = 360, cone_volume = 0, min = 1, max = 1e9f, rolloff = 1;
    std::vector<float> curve;
    float direct = 0, direct_hf = 0, room = 0, room_hf = 0;
    // Stereo that goes round in a buffer of its own is a stream from the disc: music, or the sound of a film.
    bool streamed() const { return !spatial && owned && channels == 2 && looping; }
    // mixer
    Gains gain = {};
    bool fresh = true;
    s32 block = -1;                        // decoded ADPCM block
    s16 pcm[2][65] = {};
    float low[2] = {};

    bool adpcm() const { return tag == 0x69; }
    u32 frame_bytes() const { return adpcm() ? 36 * channels : std::max(1u, channels * bits / 8); }
    u32 samples(u32 b) const { return adpcm() ? b / (36 * channels) * 64 : b / frame_bytes(); }
    u32 offset(double s) const { const u32 n = u32(s); return adpcm() ? n / 64 * 36 * channels : n * frame_bytes(); }
};

std::mutex mutex;
std::unordered_map<u32, Voice> voices;
struct Listener {
    float distance = 1, doppler = 1, rolloff = 1;
    float room = -10000, room_hf = 0, room_rolloff = 0, decay = 1.49f, decay_hf = 0.83f, reflections = -10000, reflections_delay = 0.007f, reverb = -10000, reverb_delay = 0.011f, diffusion = 100, density = 100, hf_reference = 5000;
} ear;
float bin_headroom[kBins];
u32 device_object;
SDL_AudioStream* stream;
std::thread clock_thread;
std::atomic<bool> quit{false};
std::vector<float>* recording;
float peak;

// ---- reading samples ----
constexpr s16 kSteps[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494,
                            544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
                            12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr s8 kIndex[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

void decode_block(Voice& v, u32 n) {
    v.block = s32(n);
    const u8* p = phys(v.data + n * 36 * v.channels);
    for (u32 c = 0; c < v.channels; c++) {
        const u8* h = p + c * 4;
        int value = s16(h[0] | h[1] << 8), index = std::min<int>(h[2], 88);
        v.pcm[c][0] = s16(value);
        for (u32 i = 0; i < 64; i++) {
            const u8 b = p[4 * v.channels + (i / 8) * 4 * v.channels + c * 4 + (i % 8) / 2];
            const int code = i & 1 ? b >> 4 : b & 15, step = kSteps[index];
            int d = step >> 3;
            if (code & 1) d += step >> 2;
            if (code & 2) d += step >> 1;
            if (code & 4) d += step;
            value = std::clamp(code & 8 ? value - d : value + d, -32768, 32767);
            index = std::clamp(index + kIndex[code & 7], 0, 88);
            v.pcm[c][i + 1] = s16(value);
        }
    }
}
float sample(Voice& v, u32 n, u32 c) {
    if (v.adpcm()) {
        if (s32(n / 64) != v.block) decode_block(v, n / 64);
        return v.pcm[c][n % 64] / 32768.0f;
    }
    const u8* p = phys(v.data + n * v.frame_bytes()) + c * v.bits / 8;
    if (v.bits == 8) return (float(*p) - 128) / 128;
    s16 s;
    memcpy(&s, p, 2);
    return s / 32768.0f;
}

// ---- reverb: a small network of delays, driven by the I3DL2 listener ----
struct Reverb {
    static constexpr int kLines = 8, kSize = 16384;
    static constexpr int lengths[kLines] = {1433, 1601, 1867, 2053, 2251, 2399, 2617, 2797};
    float line[kLines][kSize] = {}, pre[kSize] = {}, damp[kLines] = {}, low = 0;
    u32 at = 0;
    void run(const float* in, float* out, int n) {
        if (ear.room <= -9600) return;
        const float room = gain_of(ear.room), late = gain_of(ear.reverb) * room, early = gain_of(ear.reflections) * room;
        const float hf = 1 - std::min(1.0f, gain_of(ear.room_hf));
        float feed[kLines];
        for (int i = 0; i < kLines; i++) feed[i] = std::pow(10.0f, -3.0f * float(lengths[i]) / kRate / std::max(0.1f, ear.decay));
        const float soak = std::clamp(1 - ear.decay_hf, 0.0f, 0.9f) * 0.5f;
        const u32 d1 = u32(std::clamp(ear.reflections_delay, 0.0f, 0.3f) * kRate) + 1, d2 = std::min<u32>(d1 + u32(std::clamp(ear.reverb_delay, 0.0f, 0.1f) * kRate), kSize - 1);
        for (int s = 0; s < n; s++, at++) {
            low += (in[s] - low) * (1 - hf * 0.8f);
            pre[at % kSize] = low;
            const float e = pre[(at - d1) % kSize] * early, x = pre[(at - d2) % kSize];
            float v[kLines], sum = 0;
            for (int i = 0; i < kLines; i++) {
                const float o = line[i][(at - u32(lengths[i])) % kSize];
                damp[i] += (o - damp[i]) * (1 - soak);
                v[i] = damp[i] * feed[i];
                sum += v[i];
            }
            sum *= 2.0f / kLines;
            for (int i = 0; i < kLines; i++) line[i][at % kSize] = x + v[i] - sum;
            float* o = out + s * speakers;
            o[FL] += e + late * 0.35f * (v[0] + v[2] - v[4] + v[6]);
            o[FR] += pre[(at - d1 - 211) % kSize] * early + late * 0.35f * (v[1] - v[3] + v[5] + v[7]);
            if (speakers == 2) continue;
            o[BL] += late * 0.35f * (v[0] - v[2] + v[4] + v[6]);
            o[BR] += late * 0.35f * (v[1] + v[3] - v[5] + v[7]);
        }
    }
} reverb;

// ---- mixing ----
float envelope(const Voice& v) {
    const Envelope& e = v.eg;
    float level = 1;
    if (e.mode) {
        float t = float(v.age) / 512;
        const float sustain = float(e.sustain) / 255;
        auto phase = [&](u32 length) { const bool in = t < float(length); if (!in) t -= float(length); return in; };
        if (e.mode <= 1 && phase(e.delay)) level = 0;
        else if (e.mode <= 2 && phase(e.attack)) level = t / float(e.attack);
        else if (e.mode <= 3 && phase(e.hold)) level = 1;
        else level = e.decay ? sustain + (1 - sustain) * std::exp(-4.6f * t / float(e.decay)) : sustain;
    }
    if (v.released) {
        const float t = float(v.age - v.released) / 512;
        level = t >= float(e.release) ? 0 : v.at_release * std::exp(-6.9f * t / float(e.release));
    }
    return level;
}

// Where a sound at x to the right and z ahead is heard, between the two speakers next to it.
void place(float x, float z, float loud, float* g) {
    struct { float at; Bin bin; } const ring[] = {{-110, BL}, {-30, FL}, {30, FR}, {110, BR}, {250, BL}};  // degrees
    float a = std::atan2(x, z) * 180 / kPi;
    if (a < ring[0].at) a += 360;
    int i = 0;
    while (i < 3 && a > ring[i + 1].at) i++;
    const float t = std::clamp((a - ring[i].at) / (ring[i + 1].at - ring[i].at), 0.0f, 1.0f) * kPi / 2;
    g[ring[i].bin] += loud * std::cos(t);
    g[ring[i + 1].bin] += loud * std::sin(t);
}

void targets_of(const Voice& v, Gains& g, float* pitch, float* muffle) {
    memset(g, 0, sizeof g);
    *pitch = 1;
    *muffle = 0;
    const float level = v.volume - v.headroom;
    if (v.spatial && v.mode != 2) {
        const float d = length(v.position);
        float att = 1;
        if (!v.curve.empty()) {
            const float t = std::clamp((d - v.min) / std::max(1e-6f, v.max - v.min), 0.0f, 1.0f) * float(v.curve.size() + 1);
            const size_t i = size_t(t);
            const float a = i == 0 ? 1 : i <= v.curve.size() ? v.curve[i - 1] : 0, b = i < v.curve.size() ? v.curve[i] : 0;
            att = a + (b - a) * (t - float(i));
        } else if (d > v.min) {
            const float far_away = std::min(d, v.max);
            att = v.min / std::max(1e-6f, v.min + ear.rolloff * v.rolloff * (far_away - v.min));
        }
        float cone = 0;
        const float cl = length(v.cone);
        if (v.outside < 360 && d > 0 && cl > 0) {
            const float c = -(v.cone.x * v.position.x + v.cone.y * v.position.y + v.cone.z * v.position.z) / (d * cl);
            const float a = 2 * std::acos(std::clamp(c, -1.0f, 1.0f)) * 180 / kPi;
            cone = v.cone_volume * std::clamp((a - v.inside) / std::max(1.0f, v.outside - v.inside), 0.0f, 1.0f);
        }
        // Closer than its near distance a sound no longer comes from one side: the voices in a car are half a metre away.
        const float aside = std::min(1.0f, d / std::max(1e-4f, v.min)), pan = d > 1e-4f ? v.position.x / d * aside : 0, base = att * gain_of(level + cone);
        const float dry = base * gain_of(v.direct);
        if (speakers == 2) {
            g[0][FL] = dry * std::sqrt((1 - pan * 0.9f) * 0.5f);
            g[0][FR] = dry * std::sqrt((1 + pan * 0.9f) * 0.5f);
        } else {
            place(v.position.x, v.position.z, dry * aside, g[0]);
            g[0][FC] = dry * std::sqrt(1 - aside * aside);
        }
        g[0][kWet] = base * gain_of(v.room);
        if (d > 1e-4f) {
            if (speakers == 2) *muffle = std::max(0.0f, -v.position.z / d) * 0.35f;  // there is no speaker behind
            const float away = (v.position.x * v.velocity.x + v.position.y * v.velocity.y + v.position.z * v.velocity.z) / d * ear.distance * ear.doppler;
            *pitch = std::clamp(343.0f / std::max(60.0f, 343.0f + away), 0.5f, 2.0f);
        }
        *muffle = std::max(*muffle, 1 - gain_of(std::min(0.0f, v.direct_hf)));
        return;
    }
    for (int i = 0; i < v.bin_count; i++) {
        const u32 b = v.bins[i].bin, c = v.channels > 1 ? u32(i) & 1 : 0;
        if (b >= kBins) continue;
        const float a = gain_of(level + v.bins[i].volume - bin_headroom[b]);
        if (b == I3DL2) { g[c][kWet] += a; continue; }
        const u32 to = b < XFL ? b : b == XFL ? FL : b == XFR ? FR : b == XBL ? BL : b == XBR ? BR : kBins;
        if (to == kBins) continue;
        if (speakers == kMost) { g[c][to] += a; continue; }
        switch (to) {
        case FL: g[c][FL] += a; break;
        case FR: g[c][FR] += a; break;
        case BL: g[c][FL] += a * 0.707f; break;
        case BR: g[c][FR] += a * 0.707f; break;
        case FC: g[c][FL] += a * 0.707f; g[c][FR] += a * 0.707f; break;
        case LFE: g[c][FL] += a * 0.5f; g[c][FR] += a * 0.5f; break;
        }
    }
}

void stop(Voice& v) { v.playing = false; v.leaving = false; v.released = 0; v.fresh = true; }

void mix_voice(Voice& v, float* out, float* wet, int n) {
    Gains want;
    float pitch, muffle;
    targets_of(v, want, &pitch, &muffle);
    const float env = envelope(v);
    if (v.released && env <= 0.0005f) { stop(v); v.pos = 0; return; }
    const float loud = env * (v.streamed() ? settings.music.load() : 1);
    for (auto& c : want) for (float& g : c) g *= loud;
    if (v.fresh) { memcpy(v.gain, want, sizeof want); v.fresh = false; }
    const u32 total = v.samples(v.bytes);
    if (!total) { stop(v); return; }
    const u32 from = v.samples(v.loop_start), count = v.loop_length ? v.samples(v.loop_length) : total - std::min(from, total);
    const u32 loop_end = std::min(total, from + count);
    const bool loops = v.looping && !v.leaving && loop_end > from;
    const u32 end = loops ? loop_end : total;
    const double step = double(v.step) * pitch;
    const float inv = 1.0f / float(n);
    auto fetch = [&](s64 i, u32 c) {
        if (i < 0) i = 0;
        if (i >= s64(end)) { if (!loops) return 0.0f; i = from + (i - from) % (loop_end - from); }
        return sample(v, u32(i), c);
    };
    for (int s = 0; s < n; s++) {
        if (v.pos >= end) {
            if (!loops) { stop(v); v.pos = 0; return; }
            v.pos = from + std::fmod(v.pos - from, double(loop_end - from));
        }
        const s64 i = s64(v.pos);
        const float t = float(v.pos - double(i)), k = float(s) * inv;
        for (u32 c = 0; c < v.channels; c++) {
            const float a = fetch(i - 1, c), b = fetch(i, c), d = fetch(i + 1, c), e = fetch(i + 2, c);
            float x = b + 0.5f * t * (d - a + t * (2 * a - 5 * b + 4 * d - e + t * (3 * (b - d) + e - a)));
            v.low[c] += (x - v.low[c]) * (1 - muffle * 0.85f);
            x = v.low[c];
            for (int o = 0; o < speakers; o++) out[s * speakers + o] += x * (v.gain[c][o] + (want[c][o] - v.gain[c][o]) * k);
            wet[s] += x * (v.gain[c][kWet] + (want[c][kWet] - v.gain[c][kWet]) * k);
        }
        v.pos += step;
    }
    memcpy(v.gain, want, sizeof want);
    v.age += u32(n);
}

void mix(float* out, int n) {
    std::lock_guard l(mutex);
    const float master = settings.muted ? 0 : settings.volume.load();
    for (int done = 0; done < n; done += kBlock, out += kBlock * speakers) {
        const int k = std::min(kBlock, n - done);
        float wet[kBlock] = {};
        memset(out, 0, sizeof(float) * size_t(speakers * k));
        for (auto& [a, v] : voices) if (v.playing) mix_voice(v, out, wet, k);
        if (settings.reverb) reverb.run(wet, out, k);
        for (int i = 0; i < k * speakers; i++) {
            float x = out[i] * master;
            peak = std::max(peak * 0.99995f, std::abs(x));
            if (!settings.soft_clip) x = std::clamp(x, -1.0f, 1.0f);
            else if (std::abs(x) > 0.8f) x = std::copysign(0.8f + 0.2f * std::tanh((std::abs(x) - 0.8f) * 5), x);  // round off what would clip
            out[i] = x;
        }
        if (recording) recording->insert(recording->end(), out, out + k * speakers);
    }
}
void SDLCALL feed(void*, SDL_AudioStream* s, int more, int) {
    static thread_local std::vector<float> b;
    const int frame = speakers * int(sizeof(float));
    while (more > 0) {
        const int n = std::min(more / frame + 1, 1024);
        b.resize(size_t(n * speakers));
        mix(b.data(), n);
        SDL_PutAudioStreamData(s, b.data(), n * frame);
        more -= n * frame;
    }
}

// ---- the functions ----
#define FN(name) void name(DukeCtx* c)
#define A(i) arg(c, i)
float F(DukeCtx* c, int i) { return rd<float>(c->r[DUKE_ESP] + 4 + 4 * u32(i)); }
template <int N> FN(nothing) { ret(c, 0, N); }
template <int N, class Fn> void with(DukeCtx* c, Fn f) {
    std::lock_guard l(mutex);
    if (auto i = voices.find(A(0)); i != voices.end()) f(i->second);
    ret(c, 0, N);
}

void set_format(Voice& v, u32 f) {
    if (!f) return;
    v.tag = rd<u16>(f);
    v.channels = std::clamp<u32>(rd<u16>(f + 2), 1, 2);
    v.rate = r32(f + 4);
    v.bits = rd<u16>(f + 14) == 8 ? 8 : 16;
    v.step = float(v.rate) / kRate;
    v.block = -1;
}
void set_bins(Voice& v, u32 list) {
    v.bin_count = 0;
    if (!list) { v.bins[0] = {FL, 0}; v.bins[1] = {FR, 0}; v.bin_count = 2; return; }
    const u32 n = std::min(r32(list), 8u), p = r32(list + 4);
    for (u32 i = 0; i < n; i++) v.bins[v.bin_count++] = {r32(p + 8 * i), float(s32(r32(p + 8 * i + 4)))};
}
u32 create(u32 desc) {
    const u32 at = pool_alloc(64);
    memset(ptr(at), 0, 64);
    std::lock_guard l(mutex);
    Voice& v = voices[at];
    v = {};
    v.at = at;
    v.flags = r32(desc + 4);
    v.spatial = v.flags & 0x10;
    v.headroom = v.spatial ? 0 : 600;
    v.bytes = r32(desc + 8);
    set_format(v, r32(desc + 12));
    if (!v.spatial) set_bins(v, r32(desc + 16));
    if (v.bytes) {
        v.owned = v.data = pages_alloc(v.bytes, 0x1000, 0, kRam - 1, true);
        memset(phys(v.data), v.bits == 8 ? 0x80 : 0, v.bytes);
    }
    return at;
}
u32 the_device() {
    if (!device_object) { device_object = pool_alloc(64); memset(ptr(device_object), 0, 64); }
    return device_object;
}
FN(direct_sound_create) { w32(A(1), the_device()); ret(c, 0, 3); }
FN(create_buffer) { w32(A(2), create(A(1))); ret(c, 0, 4); }
FN(create_buffer_alone) { the_device(); w32(A(1), create(A(0))); ret(c, 0, 2); }
FN(add_ref) { u32 n = 1; { std::lock_guard l(mutex); if (auto i = voices.find(A(0)); i != voices.end()) n = ++i->second.refs; } ret(c, n, 1); }
FN(release) {
    u32 left = 0, memory = 0;
    {
        std::lock_guard l(mutex);
        if (auto i = voices.find(A(0)); i != voices.end()) {
            left = --i->second.refs;
            if (!left) { memory = i->second.owned; voices.erase(i); }
        }
    }
    if (!left && A(0) != device_object) { if (memory) pages_free(memory); pool_free(A(0)); }
    ret(c, left, 1);
}
FN(set_volume) { with<2>(c, [&](Voice& v) { v.volume = float(s32(A(1))); }); }
FN(set_headroom) { with<2>(c, [&](Voice& v) { v.headroom = float(A(1)); }); }
FN(set_pitch) { with<2>(c, [&](Voice& v) { v.step = std::pow(2.0f, float(s32(A(1))) / 4096); }); }
FN(set_frequency) { with<2>(c, [&](Voice& v) { v.step = float(A(1) ? A(1) : v.rate) / kRate; }); }
FN(set_fmt) { with<2>(c, [&](Voice& v) { set_format(v, A(1)); }); }
FN(set_mix_bins) { with<2>(c, [&](Voice& v) { set_bins(v, A(1)); }); }
FN(set_mix_bin_volumes) {
    with<2>(c, [&](Voice& v) {
        const u32 n = std::min(r32(A(1)), 8u), p = r32(A(1) + 4);
        for (u32 i = 0; i < n; i++) {
            const u32 bin = r32(p + 8 * i);
            const float vol = float(s32(r32(p + 8 * i + 4)));
            // A bin may be listed twice, once for each channel: match by position first.
            if (int(i) < v.bin_count && v.bins[i].bin == bin) v.bins[i].volume = vol;
            else for (int j = 0; j < v.bin_count; j++) if (v.bins[j].bin == bin) v.bins[j].volume = vol;
        }
    });
}
FN(set_eg) {
    with<2>(c, [&](Voice& v) {
        const u32 p = A(1);
        if (r32(p) == 1) v.eg = {r32(p + 4), r32(p + 8), r32(p + 12), r32(p + 16), r32(p + 20), r32(p + 24), r32(p + 28)};  // the amplitude envelope
    });
}
FN(play) {  // buffer, 0, 0, flags
    with<4>(c, [&](Voice& v) {
        const u32 f = A(3);
        if (!v.playing || f & 2) { if (f & 2) v.pos = 0; v.age = 0; v.fresh = true; v.block = -1; }
        v.looping = f & 1;
        v.leaving = false;
        v.released = 0;
        v.playing = v.bytes != 0;
    });
}
FN(stop_now) { with<1>(c, [&](Voice& v) { stop(v); }); }
FN(stop_ex) {  // buffer, time (64 bits), flags
    with<4>(c, [&](Voice& v) {
        const u32 f = A(3);
        if (!(f & 3)) return stop(v);
        if (!v.playing) return;
        if (f & 2) v.leaving = true;
        if (f & 1 && !v.released) { if (!v.eg.release) return stop(v); v.at_release = envelope(v); v.released = std::max<u64>(v.age, 1); v.age = v.released; }
    });
}
FN(set_loop) { with<3>(c, [&](Voice& v) { v.loop_start = A(1); v.loop_length = A(2); }); }
FN(set_data) {
    with<3>(c, [&](Voice& v) {
        if (v.owned) { pages_free(v.owned); v.owned = 0; }
        v.data = A(1) & (kRam - 1);
        v.bytes = A(1) ? std::min(A(2), kRam - v.data) : 0;
        v.loop_start = v.loop_length = 0;
        v.block = -1;
        if (!v.bytes) stop(v);
        if (v.pos >= v.samples(v.bytes)) v.pos = 0;
    });
}
FN(get_status) {
    with<2>(c, [&](Voice& v) { w32(A(1), v.playing ? 1 | (v.looping ? 4 : 0) : 0); });
}
FN(get_position) {
    with<3>(c, [&](Voice& v) {
        const u32 at = v.offset(v.pos), ahead = v.bytes ? (at + v.frame_bytes() * (v.adpcm() ? 1 : 64)) % v.bytes : 0;
        if (A(1)) w32(A(1), at);
        if (A(2)) w32(A(2), v.playing ? ahead : at);
    });
}
FN(set_position_bytes) { with<2>(c, [&](Voice& v) { v.pos = v.samples(A(1)); v.block = -1; }); }
FN(lock) {  // buffer, offset, bytes, pointer 1, size 1, pointer 2, size 2, flags
    with<8>(c, [&](Voice& v) {
        u32 at = A(1), n = A(2);
        if (A(7) & 1) at = v.offset(v.pos);
        if (A(7) & 2) n = v.bytes;
        if (v.bytes) at %= v.bytes;
        n = std::min(n, v.bytes);
        const u32 one = std::min(n, v.bytes - at);
        w32(A(3), kContig | (v.data + at));
        w32(A(4), one);
        if (A(5)) w32(A(5), n > one ? kContig | v.data : 0);
        if (A(6)) w32(A(6), n - one);
    });
}
FN(unlock) { with<5>(c, [&](Voice& v) { v.block = -1; }); }

FN(set_mode) { with<3>(c, [&](Voice& v) { v.mode = A(1); }); }
FN(set_position) { with<5>(c, [&](Voice& v) { v.position = {F(c, 1), F(c, 2), F(c, 3)}; }); }
FN(set_velocity) { with<5>(c, [&](Voice& v) { v.velocity = {F(c, 1), F(c, 2), F(c, 3)}; }); }
FN(set_cone_orientation) { with<5>(c, [&](Voice& v) { v.cone = {F(c, 1), F(c, 2), F(c, 3)}; }); }
FN(set_cone_angles) { with<4>(c, [&](Voice& v) { v.inside = float(A(1)); v.outside = float(A(2)); }); }
FN(set_cone_volume) { with<3>(c, [&](Voice& v) { v.cone_volume = float(s32(A(1))); }); }
FN(set_min) { with<3>(c, [&](Voice& v) { v.min = std::max(1e-4f, F(c, 1)); }); }
FN(set_max) { with<3>(c, [&](Voice& v) { v.max = F(c, 1); }); }
FN(set_rolloff) { with<3>(c, [&](Voice& v) { v.rolloff = F(c, 1); v.curve.clear(); }); }
FN(set_curve) {
    with<4>(c, [&](Voice& v) {
        v.curve.clear();
        for (u32 i = 0; A(1) && i < std::min(A(2), 32u); i++) v.curve.push_back(rd<float>(A(1) + 4 * i));
    });
}
FN(set_source) {
    with<3>(c, [&](Voice& v) {  // DSI3DL2BUFFER
        const u32 p = A(1);
        v.direct = float(s32(r32(p))); v.direct_hf = float(s32(r32(p + 4))); v.room = float(s32(r32(p + 8))); v.room_hf = float(s32(r32(p + 12)));
        const float obstruction = float(s32(r32(p + 20))) * rd<float>(p + 24), occlusion = float(s32(r32(p + 28))) * rd<float>(p + 32);
        v.direct += obstruction + occlusion;
        v.direct_hf += float(s32(r32(p + 20))) + float(s32(r32(p + 28)));
        v.room += occlusion;
    });
}

FN(set_bin_headroom) { std::lock_guard l(mutex); if (A(1) < kBins) bin_headroom[A(1)] = 602.0f * float(A(2)); ret(c, 0, 3); }
FN(set_distance_factor) { std::lock_guard l(mutex); ear.distance = F(c, 1); ret(c, 0, 3); }
FN(set_doppler_factor) { std::lock_guard l(mutex); ear.doppler = F(c, 1); ret(c, 0, 3); }
FN(set_rolloff_factor) { std::lock_guard l(mutex); ear.rolloff = F(c, 1); ret(c, 0, 3); }
FN(set_listener) {
    std::lock_guard l(mutex);
    const u32 p = A(1);
    ear.room = float(s32(r32(p))); ear.room_hf = float(s32(r32(p + 4))); ear.room_rolloff = rd<float>(p + 8);
    ear.decay = rd<float>(p + 12); ear.decay_hf = rd<float>(p + 16);
    ear.reflections = float(s32(r32(p + 20))); ear.reflections_delay = rd<float>(p + 24);
    ear.reverb = float(s32(r32(p + 28))); ear.reverb_delay = rd<float>(p + 32);
    ear.diffusion = rd<float>(p + 36); ear.density = rd<float>(p + 40); ear.hf_reference = rd<float>(p + 44);
    ret(c, 0, 3);
}
FN(download_effects) { if (A(3)) w32(A(3), 0); ret(c, 0, 4); }

struct Entry { const char* name; DukeFn fn; };
const Entry kEntries[] = {
    {"DirectSoundCreate", direct_sound_create}, {"DirectSoundCreateBuffer", create_buffer_alone}, {"DirectSoundUseFullHRTF", nothing<0>}, {"DirectSoundUseLightHRTF", nothing<0>}, {"DirectSoundDoWork", nothing<0>},
    {"IDirectSound_CreateSoundBuffer", create_buffer}, {"IDirectSound_SetMixBinHeadroom", set_bin_headroom}, {"IDirectSound_SetDistanceFactor", set_distance_factor}, {"IDirectSound_SetDopplerFactor", set_doppler_factor},
    {"IDirectSound_SetRolloffFactor", set_rolloff_factor}, {"IDirectSound_SetI3DL2Listener", set_listener}, {"IDirectSound_CommitDeferredSettings", nothing<1>}, {"XAudioDownloadEffectsImage", download_effects},
    {"IDirectSoundBuffer_AddRef", add_ref}, {"IDirectSoundBuffer_Release", release}, {"IDirectSoundBuffer_SetVolume", set_volume}, {"IDirectSoundBuffer_SetPitch", set_pitch}, {"IDirectSoundBuffer_SetEG", set_eg},
    {"IDirectSoundBuffer_SetHeadroom", set_headroom}, {"IDirectSoundBuffer_SetMixBins", set_mix_bins}, {"IDirectSoundBuffer_SetMixBinVolumes_8", set_mix_bin_volumes}, {"IDirectSoundBuffer_Play", play},
    {"IDirectSoundBuffer_Stop", stop_now}, {"IDirectSoundBuffer_StopEx", stop_ex}, {"IDirectSoundBuffer_SetLoopRegion", set_loop}, {"IDirectSoundBuffer_GetStatus", get_status},
    {"IDirectSoundBuffer_GetCurrentPosition", get_position}, {"IDirectSoundBuffer_SetCurrentPosition", set_position_bytes}, {"IDirectSoundBuffer_Lock", lock}, {"IDirectSoundBuffer_Unlock", unlock},
    {"IDirectSoundBuffer_SetFormat", set_fmt}, {"IDirectSoundBuffer_SetFrequency", set_frequency}, {"IDirectSoundBuffer_SetBufferData", set_data},
    {"IDirectSoundBuffer_SetConeAngles", set_cone_angles}, {"IDirectSoundBuffer_SetConeOrientation", set_cone_orientation}, {"IDirectSoundBuffer_SetConeOutsideVolume", set_cone_volume},
    {"IDirectSoundBuffer_SetMaxDistance", set_max}, {"IDirectSoundBuffer_SetMinDistance", set_min}, {"IDirectSoundBuffer_SetMode", set_mode}, {"IDirectSoundBuffer_SetPosition", set_position},
    {"IDirectSoundBuffer_SetVelocity", set_velocity}, {"IDirectSoundBuffer_SetRolloffFactor", set_rolloff}, {"IDirectSoundBuffer_SetRolloffCurve", set_curve}, {"IDirectSoundBuffer_SetI3DL2Source", set_source},
};
}  // namespace

bool start(std::string*) {
    int n = 0;
    for (auto& e : kEntries) if (const u32 a = symbol(e.name)) { replace(a, e.fn); n++; }
    if (!n) return true;
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
    const bool ready = SDL_InitSubSystem(SDL_INIT_AUDIO);
    SDL_AudioSpec has{};
    if (ready) SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &has, nullptr);
    const int wanted = settings.speakers ? settings.speakers.load() : has.channels;
    speakers = wanted >= kMost ? kMost : 2;
    console.surround = speakers == kMost;  // the game decides from this what goes to which speaker
    const SDL_AudioSpec spec{SDL_AUDIO_F32, speakers, kRate};
    if (ready) stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, nullptr);
    if (stream) SDL_ResumeAudioStreamDevice(stream);
    else {
        log("sound: no device (%s)", SDL_GetError());
        clock_thread = std::thread([] {
            auto next = std::chrono::steady_clock::now();
            float b[480 * kMost];
            while (!quit) { mix(b, 480); std::this_thread::sleep_until(next += std::chrono::milliseconds(10)); }
        });
    }
    log("sound: %d DirectSound functions replaced, %s (the device has %d channels)", n, speakers == kMost ? "5.1" : "stereo", has.channels);
    return true;
}
void shutdown() {
    quit = true;
    if (clock_thread.joinable()) clock_thread.join();
    if (stream) SDL_DestroyAudioStream(stream);
    stream = nullptr;
}
int channels() { return speakers; }
void record(std::vector<float>* into) { std::lock_guard l(mutex); recording = into; }
Stats stats() {
    std::lock_guard l(mutex);
    Stats s{u32(voices.size()), 0, peak};
    for (auto& [a, v] : voices) s.playing += v.playing;
    return s;
}

std::string describe() {
    std::lock_guard l(mutex);
    std::string out;
    for (auto& [a, v] : voices) {
        if (!v.bytes) continue;
        int loudest = 0;
        for (u32 i = 0; !v.adpcm() && v.bits == 16 && i + 1 < v.bytes; i += 2) loudest = std::max(loudest, std::abs(int(rd<s16>(kContig + v.data + i))));
        char b[256];
        std::snprintf(b, sizeof b, "%06X %s%s %s %u Hz x%u %u bits, %u bytes at %X, loop %u+%u, at %.0f, volume %.0f - %.0f, bins", a, v.playing ? "plays" : "still", v.looping ? " looped" : "", v.adpcm() ? "adpcm" : "pcm", v.rate, v.channels, v.bits, v.bytes, v.data, v.loop_start, v.loop_length, v.pos, double(v.volume), double(v.headroom));
        out += b;
        for (int i = 0; i < v.bin_count; i++) { std::snprintf(b, sizeof b, " %u:%.0f", v.bins[i].bin, double(v.bins[i].volume)); out += b; }
        if (v.spatial) { std::snprintf(b, sizeof b, ", in space at %.1f %.1f %.1f, near %g, far %g, mode %u, direct %g", double(v.position.x), double(v.position.y), double(v.position.z), double(v.min), double(v.max), v.mode, double(v.direct)); out += b; }
        std::snprintf(b, sizeof b, ", loudest %d\n", loudest);
        out += b;
    }
    return out;
}

}  // namespace duke::audio
