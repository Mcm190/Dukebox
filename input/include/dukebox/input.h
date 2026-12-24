// Controllers, keyboard and mouse as Xbox gamepads.
#pragma once
#include <SDL3/SDL.h>

#include <array>
#include <atomic>
#include <string>

#include "dukebox/runtime.h"

namespace duke::input {

enum Control { Up, Down, Left, Right, Start, Back, L3, R3, A, B, X, Y, Black, White, LT, RT, LStickLeft, LStickRight, LStickUp, LStickDown, RStickLeft, RStickRight, RStickUp, RStickDown, kControls };
const char* name(Control c);

struct Pad {  // as the game sees it: 0 to 255 for buttons and triggers, -32768 to 32767 for sticks
    u16 buttons = 0;
    u8 analog[8] = {};  // A B X Y black white LT RT
    s16 lx = 0, ly = 0, rx = 0, ry = 0;
};

// What a control is bound to. By SDL's names rather than its numbers: a file of them outlives an SDL version.
enum class Source { None, Key, Mouse, Button, Axis };
struct Binding {
    Source source = Source::None;
    std::string code;  // "W", "left" (a mouse button), "leftshoulder", "righttrigger"
    int sign = 1;      // which half of an axis
    bool bound() const { return source != Source::None; }
    bool operator==(const Binding& o) const { return source == o.source && code == o.code && (source != Source::Axis || sign == o.sign); }
    std::string text() const;  // "key:W", "mouse:left", "button:a", "axis:leftx-"; empty when unbound
    static Binding parse(const std::string& text);
};
constexpr int kSlots = 2;  // either one works
struct Bindings {
    using Device = std::array<std::array<Binding, kSlots>, kControls>;
    Device keyboard, gamepad;  // the keyboard and mouse are player one's; every controller uses `gamepad`
    static Bindings defaults();
    std::string to_text() const;
    static Bindings from_text(const std::string& text);  // what the text doesn't mention stays at its default
};
void set_bindings(const Bindings& b);

struct Settings {
    enum Mouse { Off, Steer, Look };       // mouse movement as the left stick's left and right, or as the right stick
    std::atomic<int> mouse{Off};
    std::atomic<float> mouse_speed{1};
    std::atomic<float> deadzone{0.12f};
    std::atomic<float> rumble{1};
    std::atomic<bool> blocked{false};      // the game sees nothing pressed (a menu is open)
};
extern Settings settings;

bool start(std::string* error);            // replaces the library's functions
void event(const SDL_Event& e);            // the host window's events
void update();                             // host thread, once per loop
Pad pad(int player);                       // before `blocked`
bool chord(Control a, Control b);          // both held down on any controller; menus open with it
extern void (*filter)(int player, Pad* p); // a game's own last word, or null

}  // namespace duke::input
