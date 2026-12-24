#include "canvas.h"

#include <SDL3/SDL.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <cmath>
#include <cstring>

#include "paths.h"

namespace duke::app {

Colour Colour::parse(const std::string& s, Colour otherwise) {
    if ((s.size() != 7 && s.size() != 9) || s[0] != '#') return otherwise;
    char* end = nullptr;
    u64 v = std::strtoull(s.c_str() + 1, &end, 16);
    if (*end) return otherwise;
    if (s.size() == 7) v = v << 8 | 255;
    auto part = [v](int shift) { return float(v >> shift & 255) / 255; };
    return {part(24), part(16), part(8), part(0)};
}

Canvas::Canvas() { FT_Init_FreeType(&library_); }
Canvas::~Canvas() {
    for (FT_Face f : faces_) if (f) FT_Done_Face(f);
    if (library_) FT_Done_FreeType(library_);
}

bool Canvas::load_fonts(const std::string& folder, std::string* error) {
    static const char* const files[] = {"Inter-Regular.ttf", "Inter-SemiBold.ttf", "Inter-Bold.ttf"};
    for (int i = 0; i < 3; i++) {
        const std::string file = str(path_of(folder) / files[i]);
        if (!library_ || FT_New_Face(library_, file.c_str(), 0, &faces_[i])) { faces_[i] = nullptr; *error = "The font " + file + " can't be read."; return false; }
    }
    return true;
}

bool Canvas::load_backdrop(const std::string& png) {
    SDL_Surface* file = SDL_LoadPNG(png.c_str());
    SDL_Surface* s = file ? SDL_ConvertSurface(file, SDL_PIXELFORMAT_ABGR8888) : nullptr;
    SDL_DestroySurface(file);
    if (!s) return false;
    art_ = {s->w, s->h, std::vector<u32>(size_t(s->w) * size_t(s->h))};
    for (int y = 0; y < s->h; y++) std::memcpy(&art_.px[size_t(y) * size_t(s->w)], static_cast<u8*>(s->pixels) + y * s->pitch, size_t(s->w) * 4);
    SDL_DestroySurface(s);
    return true;
}

void Canvas::begin(int width, int height, float scale) {
    w_ = width; h_ = height; scale_ = scale;
    px_.assign(size_t(w_) * size_t(h_), 0);
    clip(nullptr);
}

void Canvas::clip(const Box* b) {
    cx0_ = cy0_ = 0; cx1_ = w_; cy1_ = h_;
    if (!b) return;
    cx0_ = std::clamp(int(std::floor(b->x * scale_)), 0, w_);
    cy0_ = std::clamp(int(std::floor(b->y * scale_)), 0, h_);
    cx1_ = std::clamp(int(std::ceil(b->right() * scale_)), cx0_, w_);
    cy1_ = std::clamp(int(std::ceil(b->bottom() * scale_)), cy0_, h_);
}

void Canvas::blend(u32& d, Colour c, float cover) {
    const float a = c.a * cover;
    if (a <= 0) return;
    const u32 k = u32(std::lround((1 - a) * 256)), add = u32(std::lround(c.r * a * 255)) | u32(std::lround(c.g * a * 255)) << 8 | u32(std::lround(c.b * a * 255)) << 16 | u32(std::lround(a * 255)) << 24;
    // Two channels at a time; what is left of the old colour plus the new never exceeds 255.
    const u32 low = (d & 0xFF00FF) * k >> 8 & 0xFF00FF, high = (d >> 8 & 0xFF00FF) * k & 0xFF00FF00;
    d = k >= 256 ? d : (low | high) + add;
}

void Canvas::fill(Colour c) {
    if (measuring) return;
    u32 v = 0;
    blend(v, c, 1);
    std::fill(px_.begin(), px_.end(), v);
}

void Canvas::backdrop() {
    if (measuring || art_.px.empty()) return;
    if (fitted_.w != w_ || fitted_.h != h_) {  // kept: it only changes with the window
        fitted_ = {w_, h_, std::vector<u32>(px_.size())};
        const float k = std::max(float(w_) / float(art_.w), float(h_) / float(art_.h));
        const float ox = (float(art_.w) - float(w_) / k) / 2, oy = (float(art_.h) - float(h_) / k) / 2;
        for (int y = 0; y < h_; y++) {
            const float sy = std::clamp(oy + (float(y) + 0.5f) / k - 0.5f, 0.0f, float(art_.h - 1));
            const int y0 = int(sy), y1 = std::min(y0 + 1, art_.h - 1);
            const u32 fy = u32((sy - float(y0)) * 256);
            for (int x = 0; x < w_; x++) {
                const float sx = std::clamp(ox + (float(x) + 0.5f) / k - 0.5f, 0.0f, float(art_.w - 1));
                const int x0 = int(sx), x1 = std::min(x0 + 1, art_.w - 1);
                const u32 fx = u32((sx - float(x0)) * 256);
                auto at = [&](int ax, int ay) { return art_.px[size_t(ay) * size_t(art_.w) + size_t(ax)]; };
                u32 o = 0xFF000000;
                for (int s = 0; s < 24; s += 8) {
                    auto ch = [&](int ax, int ay) { return at(ax, ay) >> s & 255; };
                    const u32 top = ch(x0, y0) * (256 - fx) + ch(x1, y0) * fx, bottom = ch(x0, y1) * (256 - fx) + ch(x1, y1) * fx;
                    o |= (top * (256 - fy) + bottom * fy) >> 16 << s;
                }
                fitted_.px[size_t(y) * size_t(w_) + size_t(x)] = o;
            }
        }
    }
    px_ = fitted_.px;
}

// Fills where `d` (the distance to the shape's edge in pixels, negative inside) says so, with a soft edge.
template <class Distance> void Canvas::shape(float x0, float y0, float x1, float y1, Colour c, Distance d) {
    if (measuring) return;
    const int l = std::max(cx0_, int(std::floor(x0)) - 1), t = std::max(cy0_, int(std::floor(y0)) - 1);
    const int r = std::min(cx1_, int(std::ceil(x1)) + 1), b = std::min(cy1_, int(std::ceil(y1)) + 1);
    for (int y = t; y < b; y++) {
        u32* row = &px_[size_t(y) * size_t(w_)];
        for (int x = l; x < r; x++) {
            const float cover = std::clamp(0.5f - d(float(x) + 0.5f, float(y) + 0.5f), 0.0f, 1.0f);
            if (cover > 0) blend(row[x], c, cover);
        }
    }
}

static float rounded(float x, float y, float cx, float cy, float hx, float hy, float r) {
    const float qx = std::abs(x - cx) - hx + r, qy = std::abs(y - cy) - hy + r;
    return std::min(std::max(qx, qy), 0.0f) + std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) - r;
}
void Canvas::box(Box b, Colour c, float radius) {
    const float x = b.x * scale_, y = b.y * scale_, w = b.w * scale_, h = b.h * scale_, r = std::min({radius * scale_, w / 2, h / 2});
    if (w <= 0 || h <= 0) return;
    shape(x, y, x + w, y + h, c, [&, cx = x + w / 2, cy = y + h / 2](float px, float py) { return rounded(px, py, cx, cy, w / 2, h / 2, r); });
}
void Canvas::outline(Box b, Colour c, float width, float radius) {
    const float x = b.x * scale_, y = b.y * scale_, w = b.w * scale_, h = b.h * scale_, r = std::min({radius * scale_, w / 2, h / 2}), t = width * scale_ / 2;
    shape(x, y, x + w, y + h, c, [&, cx = x + w / 2, cy = y + h / 2](float px, float py) { return std::abs(rounded(px, py, cx, cy, w / 2, h / 2, r) + t) - t; });
}
void Canvas::line(float x0, float y0, float x1, float y1, float width, Colour c) {
    x0 *= scale_; y0 *= scale_; x1 *= scale_; y1 *= scale_;
    const float r = width * scale_ / 2, dx = x1 - x0, dy = y1 - y0, n = std::max(dx * dx + dy * dy, 1e-6f);
    shape(std::min(x0, x1) - r, std::min(y0, y1) - r, std::max(x0, x1) + r, std::max(y0, y1) + r, c, [&](float px, float py) {
        const float t = std::clamp(((px - x0) * dx + (py - y0) * dy) / n, 0.0f, 1.0f);
        return std::hypot(px - x0 - t * dx, py - y0 - t * dy) - r;
    });
}

// ---- text ----
static u32 next_code(const std::string& s, size_t* at) {  // UTF-8; anything else counts as one letter a byte
    const u8 c = u8(s[(*at)++]);
    const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (!more || *at + size_t(more) > s.size()) return c;
    u32 v = c & (0x3Fu >> more);
    for (int i = 0; i < more; i++) v = v << 6 | (u8(s[(*at)++]) & 0x3F);
    return v;
}

const Canvas::Glyph& Canvas::glyph(Weight weight, int size, u32 code) {
    const u64 key = u64(weight) << 60 | u64(size) << 32 | code;
    if (auto i = glyphs_.find(key); i != glyphs_.end()) return i->second;
    Glyph g;
    if (FT_Face f = faces_[int(weight)]) {
        FT_Set_Pixel_Sizes(f, 0, FT_UInt(size));
        if (!FT_Load_Char(f, code, FT_LOAD_RENDER | FT_LOAD_NO_HINTING)) {
            const FT_GlyphSlot s = f->glyph;
            g.w = int(s->bitmap.width); g.h = int(s->bitmap.rows);
            g.left = s->bitmap_left; g.top = s->bitmap_top;
            g.advance = float(s->linearHoriAdvance) / 65536;
            g.cover.resize(size_t(g.w) * size_t(g.h));
            for (int y = 0; y < g.h; y++) std::memcpy(g.cover.data() + y * g.w, s->bitmap.buffer + y * s->bitmap.pitch, size_t(g.w));
        }
    }
    return glyphs_.emplace(key, std::move(g)).first->second;
}

float Canvas::text(float x, float y, const std::string& s, float size, Colour c, Weight weight, float tracking) {
    const int px = std::max(1, int(std::lround(size * scale_)));
    float pen = x * scale_;
    const int base = int(std::lround(y * scale_));
    for (size_t i = 0; i < s.size();) {
        const Glyph& g = glyph(weight, px, next_code(s, &i));
        if (!measuring) {
            const int left = int(std::lround(pen)) + g.left, top = base - g.top;
            for (int gy = std::max(0, cy0_ - top); gy < std::min(g.h, cy1_ - top); gy++)
                for (int gx = std::max(0, cx0_ - left); gx < std::min(g.w, cx1_ - left); gx++)
                    if (const u8 v = g.cover[size_t(gy * g.w + gx)]) blend(px_[size_t(top + gy) * size_t(w_) + size_t(left + gx)], c, float(v) / 255);
        }
        pen += g.advance + tracking * scale_;
    }
    return pen / scale_ - x;
}
float Canvas::measure(const std::string& s, float size, Weight weight, float tracking) {
    const int px = std::max(1, int(std::lround(size * scale_)));
    float w = 0;
    for (size_t i = 0; i < s.size();) w += glyph(weight, px, next_code(s, &i)).advance / scale_ + tracking;
    return w;
}
void Canvas::centred(const Box& b, const std::string& s, float size, Colour c, Weight weight, float tracking) {
    text(b.mid_x() - (measure(s, size, weight, tracking) - tracking) / 2, b.mid_y() + size * 0.36f, s, size, c, weight, tracking);
}
std::vector<std::string> Canvas::wrap(const std::string& s, float size, float width, Weight weight) {
    std::vector<std::string> lines(1);
    std::string word;
    auto put = [&] {
        if (word.empty()) return;
        std::string& last = lines.back();
        if (!last.empty() && measure(last + " " + word, size, weight) > width) lines.push_back(word);
        else last += (last.empty() ? "" : " ") + word;
        word.clear();
        // A word that is wider than the line, a path for example, is cut where it has to be.
        while (measure(lines.back(), size, weight) > width && lines.back().size() > 1) {
            std::string& line = lines.back();
            size_t n = line.size();
            while (n > 1 && (measure(line.substr(0, n), size, weight) > width || (u8(line[n]) & 0xC0) == 0x80)) n--;
            std::string rest = line.substr(n);
            line.resize(n);
            lines.push_back(std::move(rest));
        }
    };
    for (char ch : s) {
        if (ch == ' ') put();
        else if (ch == '\n') { put(); lines.emplace_back(); }
        else word += ch;
    }
    put();
    return lines;
}
std::string Canvas::shorten(const std::string& s, float size, float width, Weight weight) {
    if (measure(s, size, weight) <= width) return s;
    std::string o = s;
    while (!o.empty() && measure(o + "\u2026", size, weight) > width) {
        while (o.size() > 1 && (u8(o.back()) & 0xC0) == 0x80) o.pop_back();
        o.pop_back();
    }
    return o + "\u2026";
}

}  // namespace duke::app
