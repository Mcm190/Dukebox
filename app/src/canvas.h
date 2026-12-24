// Drawing for the launcher and the menu: shapes, pictures and text into an image in memory. The same image goes to a
// window through SDL, over the game through the renderer, or into a PNG for the documentation.
#pragma once
#include <dukebox/runtime.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

struct FT_LibraryRec_;
struct FT_FaceRec_;

namespace duke::app {

struct Box {
    float x = 0, y = 0, w = 0, h = 0;
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    float mid_x() const { return x + w / 2; }
    float mid_y() const { return y + h / 2; }
    bool has(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    Box inset(float dx, float dy) const { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
};

struct Colour {
    float r = 0, g = 0, b = 0, a = 1;
    static Colour parse(const std::string& hex, Colour otherwise);  // "#rrggbb" or "#rrggbbaa"
    Colour fade(float k) const { return {r, g, b, a * k}; }
};

enum class Weight { Regular, SemiBold, Bold };

class Canvas {
public:
    Canvas();
    ~Canvas();
    bool load_fonts(const std::string& folder, std::string* error);  // Inter-Regular.ttf, -SemiBold.ttf, -Bold.ttf
    bool load_backdrop(const std::string& png);

    // Everything below is in units; `scale` pixels to one.
    void begin(int width, int height, float scale);
    float width() const { return float(w_) / scale_; }
    float height() const { return float(h_) / scale_; }
    void clip(const Box* b);  // null: the whole image

    void fill(Colour c);
    void backdrop();  // covers the image, cropped rather than stretched
    void box(Box b, Colour c, float radius = 0);
    void outline(Box b, Colour c, float width, float radius = 0);
    void disc(float x, float y, float radius, Colour c) { box({x - radius, y - radius, 2 * radius, 2 * radius}, c, radius); }
    void line(float x0, float y0, float x1, float y1, float width, Colour c);

    // `y` is the baseline. Returns how wide the text is.
    float text(float x, float y, const std::string& s, float size, Colour c, Weight weight = Weight::Regular, float tracking = 0);
    float measure(const std::string& s, float size, Weight weight = Weight::Regular, float tracking = 0);
    void centred(const Box& b, const std::string& s, float size, Colour c, Weight weight = Weight::Regular, float tracking = 0);
    std::vector<std::string> wrap(const std::string& s, float size, float width, Weight weight = Weight::Regular);
    std::string shorten(const std::string& s, float size, float width, Weight weight = Weight::Regular);  // with an ellipsis

    bool measuring = false;  // draw nothing, for a pass that only lays out
    const std::vector<u32>& pixels() const { return px_; }  // premultiplied, red in the low byte
    int pixel_width() const { return w_; }
    int pixel_height() const { return h_; }

private:
    struct Glyph { int w = 0, h = 0, left = 0, top = 0; float advance = 0; std::vector<u8> cover; };
    struct Picture { int w = 0, h = 0; std::vector<u32> px; };
    const Glyph& glyph(Weight w, int size, u32 code);
    void blend(u32& d, Colour c, float cover);
    template <class Distance> void shape(float x0, float y0, float x1, float y1, Colour c, Distance d);

    int w_ = 0, h_ = 0;
    float scale_ = 1;
    int cx0_ = 0, cy0_ = 0, cx1_ = 0, cy1_ = 0;
    std::vector<u32> px_;
    FT_LibraryRec_* library_ = nullptr;
    FT_FaceRec_* faces_[3] = {};
    std::map<u64, Glyph> glyphs_;
    Picture art_, fitted_;
};

}  // namespace duke::app
