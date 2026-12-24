#include "xbe.h"

#include <cstring>

namespace duke {

static uint32_t rd32(const std::vector<uint8_t>& b, size_t o) {
    uint32_t v = 0;
    if (o + 4 <= b.size()) std::memcpy(&v, &b[o], 4);
    return v;
}

uint32_t Xbe::u32(uint32_t va) const {
    uint32_t v = 0;
    if (in_image(va, 4)) std::memcpy(&v, &image[va - base], 4);
    return v;
}

std::string Xbe::load(std::vector<uint8_t> bytes) {
    file = std::move(bytes);
    if (file.size() < 0x178 || std::memcmp(file.data(), "XBEH", 4) != 0) return "not an Xbox executable";
    base = rd32(file, 0x104);
    header_size = rd32(file, 0x108);
    image_size = rd32(file, 0x10C);
    timestamp = rd32(file, 0x114);
    if (base != 0x10000 || image_size < header_size || image_size > (64u << 20) || header_size > file.size())
        return "damaged Xbox executable header";
    image.assign(image_size, 0);
    std::memcpy(image.data(), file.data(), header_size);
    const uint32_t cert = rd32(file, 0x118) - base;
    title_id = rd32(file, cert + 8);
    for (int i = 0; i < 40 && cert + 12 + i * 2 + 1 < file.size(); i++) {
        const char16_t c = char16_t(file[cert + 12 + i * 2] | file[cert + 13 + i * 2] << 8);
        if (!c) break;
        title += c;
    }
    const uint32_t n = rd32(file, 0x11C), sh = rd32(file, 0x120) - base;
    if (n > 256) return "damaged Xbox executable section table";
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t o = sh + i * 56;
        XbeSection s;
        s.flags = rd32(file, o);
        s.va = rd32(file, o + 4);
        s.vsize = rd32(file, o + 8);
        s.raw = rd32(file, o + 12);
        s.raw_size = rd32(file, o + 16);
        for (uint32_t p = rd32(file, o + 20) - base; p < file.size() && file[p] && s.name.size() < 32; p++) s.name += char(file[p]);
        const uint32_t copy = s.raw_size < s.vsize ? s.raw_size : s.vsize;
        if (s.va < base || uint64_t(s.va) - base + s.vsize > image.size() || uint64_t(s.raw) + copy > file.size())
            return "damaged Xbox executable: section " + s.name + " is out of range";
        std::memcpy(&image[s.va - base], &file[s.raw], copy);
        sections.push_back(std::move(s));
    }
    // Entry point and import table are obfuscated with the retail or the debug key.
    entry = rd32(file, 0x128) ^ 0xA8FC57AB;
    thunks = rd32(file, 0x158) ^ 0x5B6D40B6;
    if (!section_at(entry)) {
        entry = rd32(file, 0x128) ^ 0x94859D4B;
        thunks = rd32(file, 0x158) ^ 0xEFB1F152;
    }
    if (!section_at(entry) || !in_image(thunks, 4)) return "the entry point can't be read";
    tls = rd32(file, 0x12C);
    for (uint32_t a = thunks; in_image(a, 4) && u32(a); a += 4) imports.push_back(u32(a) & 0x7FFFFFFF);
    return "";
}

const XbeSection* Xbe::section_at(uint32_t va) const {
    for (auto& s : sections)
        if (va >= s.va && va < s.va + s.vsize) return &s;
    return nullptr;
}

uint64_t Xbe::code_hash(const std::vector<std::string>& names) const {
    uint64_t h = 0xcbf29ce484222325ull;
    for (auto& s : sections) {
        bool wanted = false;
        for (auto& n : names) wanted |= n == s.name;
        if (!wanted) continue;
        const uint32_t n = s.raw_size < s.vsize ? s.raw_size : s.vsize;
        for (uint32_t i = 0; i < n; i++) h = (h ^ file[s.raw + i]) * 0x100000001b3ull;
    }
    return h;
}

}  // namespace duke
