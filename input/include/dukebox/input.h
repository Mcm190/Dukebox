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

struct Settings {
    // Two keys per control: SDL scancodes, or 1000 + mouse button. The keyboard and mouse are player one's.
    std::array<std::array<int, 2>, kControls> keys;
    float deadzone = 0.12f;
    float mouse = 0;                       // mouse movement as the right stick, 0: off
    std::atomic<float> rumble{1};
    std::atomic<bool> blocked{false};      // the game sees nothing pressed (a menu is open)
    Settings();
};
extern Settings settings;

bool start(std::string* error);            // replaces the library's functions
void event(const SDL_Event& e);            // the host window's events
void update();                             // host thread, once per loop
Pad pad(int player);                       // before `blocked`
bool chord(Control a, Control b);          // both held down on any controller; menus open with it
extern void (*filter)(int player, Pad* p); // a game's own last word, or null

}  // namespace duke::input
