// Texture packs: PNG files named after what is in the console's memory, <16 hex digits>.png, anywhere in the
// pack's folder. They are read on a thread of their own; until one is there, the game's own texture shows.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

#include "dukebox/gpu.h"
#include "frame.h"

namespace duke::gpu {
namespace fs = std::filesystem;
namespace {

constexpr u32 kRgba = 37;  // VK_FORMAT_R8G8B8A8_UNORM

std::unordered_map<u64, fs::path> files;
std::mutex lock;
std::condition_variable wake;
struct Job { u32 id; u64 hash; fs::path file; bool save; int w, h; std::vector<u32> pixels; };
std::deque<Job> jobs;
std::vector<Replacement> done;
std::unordered_map<u64, bool> dumped;
fs::path dump_folder;
bool started = false;

fs::path path8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::string text8(const fs::path& p) { const auto s = p.u8string(); return {s.begin(), s.end()}; }

// Each level is half the one before it. Colours count by how opaque they are, or edges would turn dark.
void make_levels(const u8* top, u32 w, u32 h, Upload* u) {
    u->vk_format = kRgba;
    u->data.assign(top, top + size_t(w) * h * 4);
    u->levels.push_back({0, w * h * 4, w, h, 1});
    while (w > 1 || h > 1) {
        const u32 nw = std::max(1u, w / 2), nh = std::max(1u, h / 2), from = u->levels.back().offset, at = u32(u->data.size());
        u->data.resize(at + size_t(nw) * nh * 4);
        for (u32 y = 0; y < nh; y++) for (u32 x = 0; x < nw; x++) {
            u32 c[3] = {}, plain[3] = {}, a = 0;
            for (u32 k = 0; k < 4; k++) {
                const u8* p = &u->data[from + (size_t(std::min(y * 2 + (k >> 1), h - 1)) * w + std::min(x * 2 + (k & 1), w - 1)) * 4];
                for (int i = 0; i < 3; i++) c[i] += p[i] * p[3], plain[i] += p[i];
                a += p[3];
            }
            u8* o = &u->data[at + (size_t(y) * nw + x) * 4];
            for (int i = 0; i < 3; i++) o[i] = u8(a ? c[i] / a : plain[i] / 4);
            o[3] = u8(a / 4);
        }
        w = nw; h = nh;
        u->levels.push_back({at, w * h * 4, w, h, 1});
    }
}

void work() {
    std::unique_lock l(lock);
    for (;;) {
        wake.wait(l, [] { return !jobs.empty(); });
        Job j = std::move(jobs.front());
        jobs.pop_front();
        l.unlock();
        if (j.save) {
            SDL_Surface* s = SDL_CreateSurfaceFrom(j.w, j.h, SDL_PIXELFORMAT_ARGB8888, j.pixels.data(), j.w * 4);
            if (s) SDL_SavePNG(s, text8(j.file).c_str());
            SDL_DestroySurface(s);
            l.lock();
            continue;
        }
        Replacement r{j.id, j.hash, {}};
        SDL_Surface* png = SDL_LoadPNG(text8(j.file).c_str());
        SDL_Surface* s = png ? SDL_ConvertSurface(png, SDL_PIXELFORMAT_ABGR8888) : nullptr;
        if (s && s->w <= 8192 && s->h <= 8192) {
            std::vector<u8> px(size_t(s->w) * size_t(s->h) * 4);
            for (int y = 0; y < s->h; y++) memcpy(&px[size_t(y) * size_t(s->w) * 4], static_cast<u8*>(s->pixels) + y * s->pitch, size_t(s->w) * 4);
            make_levels(px.data(), u32(s->w), u32(s->h), &r.upload);
            r.upload.id = j.id;
        } else log("texture pack: %s can't be used (%s)", text8(j.file).c_str(), png ? "larger than 8192" : SDL_GetError());
        SDL_DestroySurface(png);
        SDL_DestroySurface(s);
        l.lock();
        if (!r.upload.levels.empty()) done.push_back(std::move(r));
    }
}
void start() { if (!started) { started = true; std::thread(work).detach(); } }

// The first level of a decoded texture as BGRA.
std::vector<u32> plain(const Upload& u) {
    const auto& top = u.levels[0];
    std::vector<u32> out(size_t(top.width) * top.height);
    const u8* s = u.data.data() + top.offset;
    const bool one = u.vk_format == 133, explicit_alpha = u.vk_format == 135;  // BC1, BC2
    if (!one && !explicit_alpha && u.vk_format != 137) { memcpy(out.data(), s, out.size() * 4); return out; }
    for (u32 by = 0; by < top.height; by += 4) for (u32 bx = 0; bx < top.width; bx += 4) {
        u8 alpha[16];
        memset(alpha, 255, sizeof alpha);
        if (!one) {
            u64 bits;
            memcpy(&bits, s, 8);
            if (explicit_alpha) for (int i = 0; i < 16; i++) alpha[i] = u8((bits >> (4 * i) & 15) * 17);
            else {
                u32 a[8] = {s[0], s[1]};
                for (u32 i = 2; i < 8; i++) a[i] = a[0] > a[1] ? ((8 - i) * a[0] + (i - 1) * a[1]) / 7 : i < 6 ? ((6 - i) * a[0] + (i - 1) * a[1]) / 5 : i == 6 ? 0 : 255;
                for (int i = 0; i < 16; i++) alpha[i] = u8(a[bits >> (16 + 3 * i) & 7]);
            }
            s += 8;
        }
        const u32 c0 = s[0] | u32(s[1]) << 8, c1 = s[2] | u32(s[3]) << 8;
        u32 bits, c[4][3];
        memcpy(&bits, s + 4, 4);
        s += 8;
        for (int i = 0; i < 2; i++) { const u32 v = i ? c1 : c0; c[i][0] = (v & 31) * 255 / 31; c[i][1] = (v >> 5 & 63) * 255 / 63; c[i][2] = (v >> 11) * 255 / 31; }
        const bool four = !one || c0 > c1;
        for (int i = 0; i < 3; i++) { c[2][i] = four ? (2 * c[0][i] + c[1][i]) / 3 : (c[0][i] + c[1][i]) / 2; c[3][i] = four ? (c[0][i] + 2 * c[1][i]) / 3 : 0; }
        for (u32 i = 0; i < 16; i++) {
            const u32 x = bx + (i & 3), y = by + (i >> 2), k = bits >> (2 * i) & 3;
            if (x < top.width && y < top.height) out[size_t(y) * top.width + x] = c[k][0] | c[k][1] << 8 | c[k][2] << 16 | u32(!four && k == 3 ? 0 : alpha[i]) << 24;
        }
    }
    return out;
}

}  // namespace

void pack_open() {
    std::error_code ec;
    if (!settings.texture_dir.empty()) {
        for (fs::recursive_directory_iterator i(path8(settings.texture_dir), ec), end; !ec && i != end; i.increment(ec)) {
            const std::string name = text8(i->path().stem());
            std::string ext = text8(i->path().extension());
            for (char& c : ext) c = char(SDL_tolower(c));
            if (ext != ".png" || name.size() < 16 || name.find_first_not_of("0123456789abcdefABCDEF") < 16) continue;
            files.emplace(std::strtoull(name.substr(0, 16).c_str(), nullptr, 16), i->path());
        }
        if (!files.empty()) log("texture pack: %zu textures", files.size());
    }
    if (!settings.texture_dump.empty()) {
        dump_folder = path8(settings.texture_dump);
        fs::create_directories(dump_folder, ec);
        log("textures are written to %s", settings.texture_dump.c_str());
    }
}

void pack_texture(u32 id, u64 hash, const Upload& u) {
    if (files.empty() && dump_folder.empty()) return;
    if (u.dims != 2 || u.levels.empty()) return;
    std::lock_guard l(lock);
    if (auto f = files.find(hash); f != files.end()) { start(); jobs.push_back({id, hash, f->second, false, 0, 0, {}}); }
    else if (!dump_folder.empty() && !std::exchange(dumped[hash], true)) {
        char name[32];
        std::snprintf(name, sizeof name, "%016llx.png", static_cast<unsigned long long>(hash));
        std::error_code ec;
        if (fs::exists(dump_folder / name, ec)) return;
        start();
        jobs.push_back({id, hash, dump_folder / name, true, int(u.levels[0].width), int(u.levels[0].height), plain(u)});
    } else return;
    wake.notify_one();
}

std::vector<Replacement> pack_ready() {
    if (files.empty()) return {};
    std::lock_guard l(lock);
    return std::exchange(done, {});
}

}  // namespace duke::gpu
