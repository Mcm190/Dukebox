// Xbox texture memory to what Vulkan takes: swizzled (Morton order) and linear layouts, palettes, packed colours.
#include "frame.h"

#include <vulkan/vulkan_core.h>

#include <algorithm>

namespace duke::gpu {

namespace {
enum Layout : u8 { Bad, Swizzled, Linear, Block };
enum Code : u8 { cNone, cY8, cAY8, cA8, cA8Y8, cA1R5G5B5, cX1R5G5B5, cA4R4G4B4, cR5G6B5, cARGB, cXRGB, cP8, cDXT1, cDXT3, cDXT5, cG8B8, cR8B8, cR6G5B5, cR5G5B5A1, cR4G4B4A4,
                 cABGR, cBGRA, cRGBA, cV8U8, cL16, cV16U16, cYUY2, cUYVY, cD16, cD24, cF16, cF24 };
struct Info { Layout layout; u8 bits; Code code; };
constexpr Info kInfo[0x42] = {
    /*00*/ {Swizzled, 8, cY8}, {Swizzled, 8, cAY8}, {Swizzled, 16, cA1R5G5B5}, {Swizzled, 16, cX1R5G5B5}, {Swizzled, 16, cA4R4G4B4}, {Swizzled, 16, cR5G6B5}, {Swizzled, 32, cARGB}, {Swizzled, 32, cXRGB},
    /*08*/ {}, {}, {}, {Swizzled, 8, cP8}, {Block, 4, cDXT1}, {}, {Block, 8, cDXT3}, {Block, 8, cDXT5},
    /*10*/ {Linear, 16, cA1R5G5B5}, {Linear, 16, cR5G6B5}, {Linear, 32, cARGB}, {Linear, 8, cY8}, {}, {}, {Linear, 16, cR8B8}, {Linear, 16, cG8B8},
    /*18*/ {}, {Swizzled, 8, cA8}, {Swizzled, 16, cA8Y8}, {Linear, 8, cAY8}, {Linear, 16, cX1R5G5B5}, {Linear, 16, cA4R4G4B4}, {Linear, 32, cXRGB}, {Linear, 8, cA8},
    /*20*/ {Linear, 16, cA8Y8}, {}, {}, {}, {Linear, 16, cYUY2}, {Linear, 16, cUYVY}, {}, {Swizzled, 16, cR6G5B5},
    /*28*/ {Swizzled, 16, cV8U8}, {Swizzled, 16, cR8B8}, {Swizzled, 32, cD24}, {Swizzled, 32, cF24}, {Swizzled, 16, cD16}, {Swizzled, 16, cF16}, {Linear, 32, cD24}, {Linear, 32, cF24},
    /*30*/ {Linear, 16, cD16}, {Linear, 16, cF16}, {Swizzled, 16, cL16}, {Swizzled, 32, cV16U16}, {}, {Linear, 16, cL16}, {Linear, 32, cV16U16}, {},
    /*38*/ {Swizzled, 16, cR5G5B5A1}, {Swizzled, 16, cR4G4B4A4}, {Swizzled, 32, cABGR}, {Swizzled, 32, cBGRA}, {Swizzled, 32, cRGBA}, {Linear, 16, cR5G5B5A1}, {Linear, 16, cR4G4B4A4}, {Linear, 32, cABGR},
    /*40*/ {Linear, 32, cBGRA}, {Linear, 32, cRGBA}};
constexpr Info info(u32 c) { return c < 0x42 ? kInfo[c] : Info{}; }

inline u8 x5(u32 v) { return u8((v & 31) * 255 / 31); }
inline u8 x6(u32 v) { return u8((v & 63) * 255 / 63); }
inline u8 x4(u32 v) { return u8((v & 15) * 17); }
inline u32 bgra(u32 r, u32 g, u32 b, u32 a) { return b | g << 8 | r << 16 | a << 24; }
inline u8 sat(int v) { return u8(std::clamp(v, 0, 255)); }

u32 texel(Code c, const u8* p, const u32* pal) {
    const u32 v2 = p[0] | u32(p[1]) << 8;
    auto v4 = [&] { u32 v; memcpy(&v, p, 4); return v; };
    switch (c) {
    case cY8: return bgra(p[0], p[0], p[0], 255);
    case cAY8: return p[0] * 0x01010101u;
    case cA8: return bgra(255, 255, 255, p[0]);
    case cA8Y8: return bgra(p[0], p[0], p[0], p[1]);
    case cA1R5G5B5: return bgra(x5(v2 >> 10), x5(v2 >> 5), x5(v2), v2 & 0x8000 ? 255 : 0);
    case cX1R5G5B5: return bgra(x5(v2 >> 10), x5(v2 >> 5), x5(v2), 255);
    case cA4R4G4B4: return bgra(x4(v2 >> 8), x4(v2 >> 4), x4(v2), x4(v2 >> 12));
    case cR5G6B5: return bgra(x5(v2 >> 11), x6(v2 >> 5), x5(v2), 255);
    case cR6G5B5: return bgra(x6(v2 >> 10), x5(v2 >> 5), x5(v2), 255);
    case cR5G5B5A1: return bgra(x5(v2 >> 11), x5(v2 >> 6), x5(v2 >> 1), v2 & 1 ? 255 : 0);
    case cR4G4B4A4: return bgra(x4(v2 >> 12), x4(v2 >> 8), x4(v2 >> 4), x4(v2));
    case cARGB: return v4();
    case cXRGB: return v4() | 0xFF000000u;
    case cABGR: { const u32 v = v4(); return bgra(v & 255, v >> 8 & 255, v >> 16 & 255, v >> 24); }
    case cBGRA: { const u32 v = v4(); return bgra(v >> 8 & 255, v >> 16 & 255, v >> 24, v & 255); }
    case cRGBA: { const u32 v = v4(); return bgra(v >> 24, v >> 16 & 255, v >> 8 & 255, v & 255); }
    case cP8: return pal ? pal[p[0]] : 0xFFFFFFFFu;
    case cG8B8: return bgra(p[0], p[1], p[0], p[1]);
    case cV8U8: return p[0] | u32(p[1]) << 8 | u32(p[0]) << 16 | u32(p[1]) << 24;
    case cR8B8: return bgra(p[1], p[0], p[0], p[1]);
    case cL16: return bgra(255, p[1], p[0], 255);
    case cD16: { const u32 d = p[1]; return bgra(d, d, d, 255); }
    case cD24: { const u32 d = p[3]; return bgra(d, d, d, 255); }
    default: return 0xFFFF00FFu;
    }
}

// Morton order as the graphics chip lays it out: the bits of x, y (and z) interleave while each still has some.
struct Morton {
    u32 mx = 0, my = 0, mz = 0;
    Morton(u32 w, u32 h, u32 d) {
        u32 bit = 1;
        for (u32 i = 1; i < w || i < h || i < d; i <<= 1) {
            if (i < w) mx |= bit, bit <<= 1;
            if (i < h) my |= bit, bit <<= 1;
            if (i < d) mz |= bit, bit <<= 1;
        }
    }
};
}  // namespace

u32 format_bits(u32 c) { return info(c).bits; }
bool format_is_depth(u32 c) { return c >= 0x2A && c <= 0x31; }

bool texture_info(u32 data, u32 format, u32 size, TextureInfo* t) {
    *t = {};
    t->data = data; t->format = format; t->size = size;
    t->color = format >> 8 & 0xFF;
    const Info i = info(t->color);
    if (i.layout == Bad) return false;
    t->linear = i.layout == Linear;
    t->dims = format & 4 ? 6 : (format >> 4 & 15) == 3 ? 3 : 2;
    if (size) {
        t->width = (size & 0xFFF) + 1;
        t->height = (size >> 12 & 0xFFF) + 1;
        t->pitch = ((size >> 24) + 1) * 64;
        t->bytes = t->pitch * t->height;
        return true;
    }
    t->width = 1u << (format >> 20 & 15);
    t->height = 1u << (format >> 24 & 15);
    t->depth = t->dims == 3 ? 1u << (format >> 28 & 15) : 1;
    t->levels = std::max(1u, format >> 16 & 15);
    u32 full = 1;
    while ((std::max({t->width, t->height, t->depth}) >> full) > 0) full++;
    t->levels = std::min(t->levels, full);
    for (u32 l = 0; l < t->levels; l++) {
        const u32 w = std::max(1u, t->width >> l), h = std::max(1u, t->height >> l), d = std::max(1u, t->depth >> l);
        t->bytes += i.layout == Block ? ((w + 3) / 4) * ((h + 3) / 4) * d * i.bits * 2 : w * h * d * i.bits / 8;
    }
    if (t->dims == 6) t->bytes = ((t->bytes + 127) & ~127u) * 6;
    t->pitch = t->width * i.bits / 8;
    return true;
}

bool texture_decode(const TextureInfo& t, const u8* memory, const u32* palette, Upload* out) {
    const Info i = info(t.color);
    out->dims = t.dims;
    out->levels.clear();
    out->vk_format = i.code == cDXT1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : i.code == cDXT3 ? VK_FORMAT_BC2_UNORM_BLOCK : i.code == cDXT5 ? VK_FORMAT_BC3_UNORM_BLOCK
                   : i.code == cV8U8 ? VK_FORMAT_R8G8B8A8_SNORM : VK_FORMAT_B8G8R8A8_UNORM;
    const u32 faces = t.dims == 6 ? 6 : 1, bpp = i.bits / 8;
    const u32 face_bytes = t.bytes / faces;
    size_t at = 0;
    for (u32 f = 0; f < faces; f++) {
        const u8* src = memory + size_t(f) * face_bytes;
        for (u32 l = 0; l < t.levels; l++) {
            const u32 w = std::max(1u, t.width >> l), h = std::max(1u, t.height >> l), d = std::max(1u, t.depth >> l);
            const u32 bytes = i.layout == Block ? ((w + 3) / 4) * ((h + 3) / 4) * d * i.bits * 2 : w * h * d * 4;
            out->levels.push_back({u32(at), bytes, w, h, d});
            out->data.resize(at + bytes);
            u32* dst = reinterpret_cast<u32*>(out->data.data() + at);
            if (i.layout == Block) {
                memcpy(dst, src, bytes);
                src += bytes;
            } else if (i.layout == Linear) {
                for (u32 y = 0; y < h; y++) {
                    const u8* row = src + size_t(y) * t.pitch;
                    if (i.code == cARGB) memcpy(dst + size_t(y) * w, row, w * 4);
                    else if (i.code == cYUY2 || i.code == cUYVY) {
                        const int o = i.code == cYUY2 ? 0 : 1;
                        for (u32 x = 0; x < w; x++) {
                            const u8* p = row + (x & ~1u) * 2;
                            const int Y = 298 * (row[x * 2 + o] - 16), U = p[1 - o] - 128, V = p[3 - o] - 128;
                            dst[y * w + x] = bgra(sat((Y + 409 * V + 128) >> 8), sat((Y - 100 * U - 208 * V + 128) >> 8), sat((Y + 516 * U + 128) >> 8), 255);
                        }
                    } else for (u32 x = 0; x < w; x++) dst[y * w + x] = texel(i.code, row + x * bpp, palette);
                }
            } else {
                const Morton m(w, h, d);
                u32 mz = 0;
                for (u32 z = 0; z < d; z++, mz = (mz - m.mz) & m.mz) {
                    u32 my = 0;
                    for (u32 y = 0; y < h; y++, my = (my - m.my) & m.my) {
                        u32 mx = 0;
                        for (u32 x = 0; x < w; x++, mx = (mx - m.mx) & m.mx) *dst++ = texel(i.code, src + size_t(mx | my | mz) * bpp, palette);
                    }
                }
                src += size_t(w) * h * d * bpp;
            }
            at += bytes;
            at = (at + 15) & ~size_t(15);
        }
    }
    return true;
}

}  // namespace duke::gpu
