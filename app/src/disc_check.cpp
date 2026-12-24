#include "disc_check.h"

#include <SDL3/SDL_stdinc.h>
#include <dukebox/runtime.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <toml++/toml.hpp>

#include "paths.h"

namespace duke::app {

GameInfo load_game_info(const std::filesystem::path& file) {
    GameInfo g;
    try {
        std::ifstream in(file, std::ios::binary);
        if (!in) throw std::runtime_error(str(file.filename()) + " is missing. Extract the whole download again.");
        const toml::table t = toml::parse(in);
        g.prefer = t["game"]["prefer"].value_or(std::string());
        g.code_hash = std::strtoull(t["game"]["code_hash"].value_or(std::string()).c_str(), nullptr, 16);
        if (const toml::array* a = t["code"]["sections"].as_array())
            for (const auto& s : *a) g.sections.push_back(s.value_or(std::string()));
        if (!g.code_hash || g.sections.empty()) g.error = str(file.filename()) + " does not name its game";
    } catch (const std::exception& e) { g.error = e.what(); }
    return g;
}

// The same sum as translator/src/xbe.cpp's; 0 when this is not an Xbox executable.
static u64 hash_code(const std::vector<u8>& f, const std::vector<std::string>& wanted) {
    auto rd = [&](size_t at) { u32 v = 0; if (at + 4 <= f.size()) std::memcpy(&v, &f[at], 4); return v; };
    if (f.size() < 0x178 || std::memcmp(f.data(), "XBEH", 4) != 0) return 0;
    const u32 base = rd(0x104), count = rd(0x11C), headers = rd(0x120) - base;
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < count && i < 256; i++) {
        const size_t s = size_t(headers) + i * 56;
        const u32 raw = rd(s + 12), size = std::min(rd(s + 8), rd(s + 16)), name = rd(s + 20) - base;
        std::string n;
        for (size_t c = name; c < f.size() && f[c] && n.size() < 64; c++) n += char(f[c]);
        if (std::find(wanted.begin(), wanted.end(), n) == wanted.end()) continue;
        if (u64(raw) + size > f.size()) return 0;
        for (u32 b = 0; b < size; b++) h = (h ^ f[raw + b]) * 0x100000001b3ull;
    }
    return h;
}

Found look_at_disc(const std::string& image, const GameInfo& game) {
    Found o;
    const auto disc = open_disc(image, &o.why);
    if (!disc) { if (o.why.empty()) o.why = "it is not an Xbox disc"; return o; }
    o.kind = Found::Other;
    for (const auto& e : disc->root.children) {
        if (e.dir || !str(path_of(e.name).extension()).size() || SDL_strcasecmp(str(path_of(e.name).extension()).c_str(), ".xbe") != 0) continue;
        std::vector<u8> f;
        if (!disc->read_file(e.name, &f) || hash_code(f, game.sections) != game.code_hash) continue;
        const bool best = game.prefer.empty() || std::search(f.begin(), f.end(), game.prefer.begin(), game.prefer.end()) != f.end();
        if (o.kind == Found::Right && !best) continue;
        o.kind = Found::Right;
        o.program = std::move(f);
        if (best) break;
    }
    return o;
}

}  // namespace duke::app
