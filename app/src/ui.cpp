#include "ui.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <toml++/toml.hpp>

#include "paths.h"

namespace duke::app {

void Theme::load(const std::string& file) {
    std::ifstream in(path_of(file), std::ios::binary);
    if (!in) return;
    try {
        const toml::table t = toml::parse(in);
        title = t["title"].value_or(title);
        const std::pair<const char*, Colour*> names[] = {{"ground", &ground}, {"ink", &ink}, {"item", &item}, {"item_ink", &item_ink}, {"picked", &picked}, {"picked_ink", &picked_ink}, {"panel", &panel}, {"panel_ink", &panel_ink}, {"accent", &accent}, {"accent_ink", &accent_ink}};
        for (auto& [name, c] : names) *c = Colour::parse(t["colours"][name].value_or(std::string()), *c);
    } catch (const std::exception& e) { log("theme.toml: %s", e.what()); }
}

// ---- events ----
void Ui::push(Act a, float x, float y) {
    if (events_.size() > 200) return;
    // Only the last of several movements matters.
    if (!events_.empty() && events_.back().act == a && (a == Act::Point || a == Act::Drag)) events_.pop_back();
    events_.push_back({a, x, y});
}
void Ui::hold(Act a, bool down) {
    if (down) { push(a); held_ = a; repeat_at_ = SDL_GetTicks() + 380; }
    else if (held_ == a) held_ = Act::None;
}
void Ui::reset() {
    events_.clear();
    held_ = Act::None;
    held_item_.clear();
    stick_[0] = stick_[1] = 0;
    dirty_ = true;
}

void Ui::event(const SDL_Event& e, float density) {
    if (grab && grab(e)) { dirty_ = true; return; }
    const float k = density / scale_;
    auto device = [this](SDL_GamepadType t) { if (t != pad_) { pad_ = t; dirty_ = true; } };
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = e.key.down;
        if (e.key.repeat || (e.key.mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL | SDL_KMOD_GUI))) return;
        if (down) device(SDL_GAMEPAD_TYPE_UNKNOWN);
        switch (e.key.key) {
        case SDLK_UP: hold(Act::Up, down); break;
        case SDLK_DOWN: hold(Act::Down, down); break;
        case SDLK_LEFT: hold(Act::Left, down); break;
        case SDLK_RIGHT: hold(Act::Right, down); break;
        case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE: if (down) push(Act::Ok); break;
        case SDLK_ESCAPE: case SDLK_BACKSPACE: if (down) push(Act::Back); break;
        case SDLK_DELETE: if (down) push(Act::Clear); break;
        case SDLK_TAB: if (down) push(e.key.mod & SDL_KMOD_SHIFT ? Act::PreviousTab : Act::NextTab); break;
        case SDLK_Q: case SDLK_PAGEUP: if (down) push(Act::PreviousTab); break;
        case SDLK_E: case SDLK_PAGEDOWN: if (down) push(Act::NextTab); break;
        default: break;
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = e.gbutton.down;
        if (down) device(SDL_GetGamepadTypeForID(e.gbutton.which) == SDL_GAMEPAD_TYPE_UNKNOWN ? SDL_GAMEPAD_TYPE_STANDARD : SDL_GetGamepadTypeForID(e.gbutton.which));
        switch (e.gbutton.button) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP: hold(Act::Up, down); break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: hold(Act::Down, down); break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: hold(Act::Left, down); break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: hold(Act::Right, down); break;
        case SDL_GAMEPAD_BUTTON_SOUTH: case SDL_GAMEPAD_BUTTON_START: if (down) push(Act::Ok); break;
        case SDL_GAMEPAD_BUTTON_EAST: if (down) push(Act::Back); break;
        case SDL_GAMEPAD_BUTTON_WEST: if (down) push(Act::Clear); break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: if (down) push(Act::PreviousTab); break;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: if (down) push(Act::NextTab); break;
        default: break;
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        const int axis = e.gaxis.axis;
        if (axis != SDL_GAMEPAD_AXIS_LEFTX && axis != SDL_GAMEPAD_AXIS_LEFTY) return;
        int& was = stick_[axis == SDL_GAMEPAD_AXIS_LEFTY];
        // Let go later than it was taken, so a stick resting near the line does not flutter.
        const int limit = was ? 12000 : 20000, is = e.gaxis.value > limit ? 1 : e.gaxis.value < -limit ? -1 : 0;
        if (is == was) return;
        const Act minus = axis == SDL_GAMEPAD_AXIS_LEFTX ? Act::Left : Act::Up, plus = axis == SDL_GAMEPAD_AXIS_LEFTX ? Act::Right : Act::Down;
        if (was) hold(was < 0 ? minus : plus, false);
        if (is) { device(SDL_GetGamepadTypeForID(e.gaxis.which)); hold(is < 0 ? minus : plus, true); }
        was = is;
        break;
    }
    case SDL_EVENT_MOUSE_MOTION: push(held_item_.empty() ? Act::Point : Act::Drag, e.motion.x * k, e.motion.y * k); break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: if (e.button.button == SDL_BUTTON_LEFT) { push(Act::Point, e.button.x * k, e.button.y * k); push(Act::Press, e.button.x * k, e.button.y * k); } break;
    case SDL_EVENT_MOUSE_BUTTON_UP: if (e.button.button == SDL_BUTTON_LEFT) push(Act::Release, e.button.x * k, e.button.y * k); break;
    case SDL_EVENT_MOUSE_WHEEL: push(Act::Wheel, e.wheel.mouse_x * k, e.wheel.y); break;
    default: break;
    }
}

bool Ui::run(int width, int height, const std::function<void()>& screen) {
    if (width <= 0 || height <= 0) return false;
    if (width != width_ || height != height_) { width_ = width; height_ = height; dirty_ = true; follow_ = true; }
    scale_ = std::min(float(height) / 720, float(width) / 1000);
    if (held_ != Act::None && SDL_GetTicks() >= repeat_at_) { push(held_); repeat_at_ = SDL_GetTicks() + 85; }
    canvas.measuring = true;
    while (!events_.empty()) {
        now_ = events_.front();
        events_.pop_front();
        if (now_.act != Act::Wheel) { if (now_.act >= Act::Point) { px_ = now_.x; py_ = now_.y; } }
        used_ = false;
        pass(screen);
        if (!used_ && now_.act >= Act::Up && now_.act <= Act::Right) move(now_.act);
        if (now_.act == Act::Release) held_item_.clear();
        if (now_.act != Act::Point) dirty_ = true;
    }
    now_ = {};
    used_ = false;
    if (!dirty_) { canvas.measuring = false; return false; }
    // Twice: the focus may need to go somewhere first, and a list needs to know its height to follow it.
    for (int i = 0; i < 2; i++) {
        pass(screen);
        const bool there = std::any_of(items_.begin(), items_.end(), [&](const Placed& p) { return p.id == focus_; });
        if (!there && !items_.empty()) focus_ = items_.front().id;
        if (follow_) bring_into_view();
    }
    follow_ = false;
    canvas.measuring = false;
    canvas.begin(width, height, scale_);
    pass(screen);
    dirty_ = false;
    return true;
}

void Ui::pass(const std::function<void()>& screen) {
    if (canvas.measuring && (canvas.pixel_width() != width_ || canvas.pixel_height() != height_)) canvas.begin(width_, height_, scale_);
    items_.clear();
    list_.clear();
    screen();
}

void Ui::move(Act a) {
    const Placed* from = nullptr;
    for (auto& p : items_) if (p.id == focus_) from = &p;
    if (!from) return;
    const bool upright = a == Act::Up || a == Act::Down;
    const float sign = a == Act::Up || a == Act::Left ? -1.0f : 1.0f;
    const Placed* best = nullptr;
    float least = 1e9f;
    // Within a list first. From outside, only what shows of one counts.
    for (int inside = from->list.empty() ? 0 : 1; inside >= 0 && !best; inside--)
        for (auto& p : items_) {
            if (&p == from || (inside && p.list != from->list)) continue;
            if (!inside && !p.list.empty()) {
                if (p.list == from->list) continue;
                const Box& v = lists_[p.list].view;
                if (p.box.mid_y() < v.y || p.box.mid_y() > v.bottom()) continue;
            }
            const Box &f = from->box, &t = p.box;
            const float along = sign * (upright ? t.mid_y() - f.mid_y() : t.mid_x() - f.mid_x());
            const float aside = std::max(0.0f, upright ? std::max(t.x - f.right(), f.x - t.right()) : std::max(t.y - f.bottom(), f.y - t.bottom()));
            const float skew = std::abs(upright ? t.mid_x() - f.mid_x() : t.mid_y() - f.mid_y());
            if (along < 2 || (!upright && aside > 0)) continue;
            const float cost = along + 3 * aside + 0.05f * skew;
            if (cost < least) { least = cost; best = &p; }
        }
    if (best) set_focus(best->id);
}

void Ui::bring_into_view() {
    for (auto& p : items_) {
        if (p.id != focus_ || p.list.empty()) continue;
        List& l = lists_[p.list];
        constexpr float kMargin = 26;
        if (p.box.y - kMargin < l.view.y) l.offset -= l.view.y + kMargin - p.box.y;
        else if (p.box.bottom() + kMargin > l.view.bottom()) l.offset += p.box.bottom() + kMargin - l.view.bottom();
        l.offset = std::clamp(l.offset, 0.0f, std::max(0.0f, l.height - l.view.h));
    }
}

// ---- what a screen asks ----
bool Ui::took(Act a) {
    if (now_.act != a || used_) return false;
    used_ = true;
    return true;
}
bool Ui::pressed(Box b) {
    if (now_.act != Act::Press || used_ || !b.has(px_, py_) || (!list_.empty() && !lists_[list_].view.has(px_, py_))) return false;
    used_ = true;
    return true;
}
Ui::Item Ui::item(const std::string& id, Box b, bool wide) {
    items_.push_back({id, b, list_});
    const bool under = b.has(px_, py_) && (list_.empty() || lists_[list_].view.has(px_, py_));
    if (now_.act == Act::Point && under && focus_ != id) { focus_ = id; dirty_ = true; }
    Item i;
    i.focus = focus_ == id;
    if (!i.focus) return i;
    i.ok = !wide && now_.act == Act::Press && under ? took(Act::Press) : took(Act::Ok);
    i.clear = took(Act::Clear);
    if (wide) { i.left = took(Act::Left); i.right = took(Act::Right); }
    return i;
}
bool Ui::dragging(const std::string& id, Box b, float* across) {
    if (pressed(b.inset(-8, -8))) held_item_ = id;
    else if (held_item_ != id || now_.act != Act::Drag) return false;
    *across = std::clamp((px_ - b.x) / b.w, 0.0f, 1.0f);
    return true;
}

float Ui::begin_list(const std::string& id, Box view) {
    list_ = id;
    List& l = lists_[id];
    l.view = view;
    if (now_.act == Act::Wheel && view.has(px_, py_) && !used_) { used_ = true; l.offset -= now_.y * 60; }
    l.offset = std::clamp(l.offset, 0.0f, std::max(0.0f, l.height - view.h));
    canvas.clip(&view);
    return view.y - l.offset;
}
void Ui::end_list(float bottom) {
    List& l = lists_[list_];
    l.height = bottom - (l.view.y - l.offset);
    if (l.height > l.view.h + 1) {
        const float h = l.view.h * l.view.h / l.height, y = l.view.y + (l.view.h - h) * l.offset / (l.height - l.view.h);
        canvas.box({l.view.right() - 5, y, 4, h}, theme.panel_ink.fade(0.35f), 2);
    }
    canvas.clip(nullptr);
    list_.clear();
}

bool Ui::button(const std::string& id, Box b, const std::string& label, float size, Colour back, Colour ink, Colour back_picked, Colour ink_picked, float radius) {
    const Item i = item(id, b);
    canvas.box(b, i.focus ? back_picked : back, radius);
    canvas.centred(b, label, size, i.focus ? ink_picked : ink, Weight::SemiBold, size * 0.04f);
    return i.ok;
}

// ---- names of buttons ----
static bool playstation(SDL_GamepadType t) { return t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5; }

std::string button_name(SDL_GamepadType type, SDL_GamepadButton b) {
    const bool ps = playstation(type), nintendo = type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ps ? "Cross" : nintendo ? "B" : "A";
    case SDL_GAMEPAD_BUTTON_EAST: return ps ? "Circle" : nintendo ? "A" : "B";
    case SDL_GAMEPAD_BUTTON_WEST: return ps ? "Square" : nintendo ? "Y" : "X";
    case SDL_GAMEPAD_BUTTON_NORTH: return ps ? "Triangle" : nintendo ? "X" : "Y";
    case SDL_GAMEPAD_BUTTON_BACK: return type == SDL_GAMEPAD_TYPE_PS4 ? "Share" : type == SDL_GAMEPAD_TYPE_PS5 ? "Create" : ps ? "Select" : nintendo ? "Minus" : type == SDL_GAMEPAD_TYPE_XBOXONE ? "View" : "Back";
    case SDL_GAMEPAD_BUTTON_START: return type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5 ? "Options" : nintendo ? "Plus" : type == SDL_GAMEPAD_TYPE_XBOXONE ? "Menu" : "Start";
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return "Left stick click";
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return "Right stick click";
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ps ? "L1" : nintendo ? "L" : "LB";
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ps ? "R1" : nintendo ? "R" : "RB";
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return "D-pad up";
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "D-pad down";
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "D-pad left";
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "D-pad right";
    case SDL_GAMEPAD_BUTTON_GUIDE: return ps ? "PS" : "Guide";
    case SDL_GAMEPAD_BUTTON_TOUCHPAD: return "Touchpad";
    default: { const char* n = SDL_GetGamepadStringForButton(b); return n ? n : "?"; }
    }
}

float Ui::hint(float x, float y, Act a, const std::string& what, Colour c) {
    const float size = 14, start = x;
    auto cap = [&](const std::string& s) {  // a key, or a shoulder button
        const float w = std::max(24.0f, canvas.measure(s, 12, Weight::SemiBold) + 14);
        canvas.outline({x, y - 11, w, 22}, c.fade(0.7f), 1.3f, 5);
        canvas.centred({x, y - 11, w, 22}, s, 12, c, Weight::SemiBold);
        x += w + 5;
    };
    auto face = [&](SDL_GamepadButton b) {
        const float cx = x + 11;
        canvas.outline({x, y - 11, 22, 22}, c.fade(0.8f), 1.3f, 11);
        if (!playstation(pad_)) canvas.centred({x, y - 11, 22, 22}, button_name(pad_, b), 12.5f, c, Weight::Bold);
        else if (b == SDL_GAMEPAD_BUTTON_SOUTH) { canvas.line(cx - 4, y - 4, cx + 4, y + 4, 1.7f, c); canvas.line(cx - 4, y + 4, cx + 4, y - 4, 1.7f, c); }
        else if (b == SDL_GAMEPAD_BUTTON_EAST) canvas.outline({cx - 5, y - 5, 10, 10}, c, 1.7f, 5);
        else canvas.outline({cx - 4.5f, y - 4.5f, 9, 9}, c, 1.7f);
        x += 27;
    };
    const bool pad = with_controller();
    switch (a) {
    case Act::Ok: if (pad) face(SDL_GAMEPAD_BUTTON_SOUTH); else cap("Enter"); break;
    case Act::Back: if (pad) face(SDL_GAMEPAD_BUTTON_EAST); else cap("Esc"); break;
    case Act::Clear: if (pad) face(SDL_GAMEPAD_BUTTON_WEST); else cap("Del"); break;
    case Act::PreviousTab: cap(pad ? button_name(pad_, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) : "Q"); break;
    case Act::NextTab: cap(pad ? button_name(pad_, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) : "E"); break;
    case Act::Left: case Act::Right:
        for (float d : {-1.0f, 1.0f}) { const float cx = x + 6; canvas.line(cx - 3 * d, y - 5, cx + 3 * d, y, 1.9f, c); canvas.line(cx + 3 * d, y, cx - 3 * d, y + 5, 1.9f, c); x += 14; }
        x += 2;
        break;
    default: break;
    }
    if (!what.empty()) x += canvas.text(x + 1, y + 5, what, size, c) + 1;
    return x - start;
}

}  // namespace duke::app
