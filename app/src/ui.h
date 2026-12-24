// The controls of the launcher and the menu. A screen is a function that draws itself from top to bottom and asks, as
// it goes, whether each of its items was used. It runs once for every key, button or mouse event without drawing, so
// that what an event changes is settled before the next one, and then once more to draw.
//
// Everything works with a controller, a keyboard or a mouse alone. One item has the focus; pointing at an item gives
// it the focus too, so there is a single highlight on the screen.
#pragma once
#include <SDL3/SDL.h>

#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "canvas.h"

namespace duke::app {

// A port's colours and backdrop: <port's theme folder>/theme.toml.
struct Theme {
    std::string title;                               // instead of the port's own
    Colour ground{0.09f, 0.09f, 0.1f};               // behind the launcher when there is no backdrop
    Colour ink{1, 1, 1};                             // text on it
    Colour item{0.16f, 0.16f, 0.18f}, item_ink{1, 1, 1};      // the launcher's buttons
    Colour picked{0.36f, 0.42f, 0.95f}, picked_ink{1, 1, 1};  // the one in focus
    Colour panel{0.07f, 0.07f, 0.08f, 0.97f}, panel_ink{0.95f, 0.95f, 0.96f};
    Colour accent{0.55f, 0.62f, 1}, accent_ink{0.05f, 0.05f, 0.08f};
    void load(const std::string& file);
};

class Ui {
public:
    enum class Act { None, Up, Down, Left, Right, Ok, Back, Clear, PreviousTab, NextTab, Point, Press, Drag, Release, Wheel };

    Canvas canvas;
    Theme theme;

    // ---- the window's side ----
    void event(const SDL_Event& e, float density);  // density: pixels in one of the window's units
    // Answers what has happened since. True when there is a new picture in `canvas`.
    bool run(int width, int height, const std::function<void()>& screen);
    void redraw() { dirty_ = true; }
    void reset();                                    // nothing is held down or waiting any more
    // While set, sees every event first; true keeps it from the screen.
    std::function<bool(const SDL_Event&)> grab;

    // ---- the screen's side ----
    struct Item { bool focus = false, ok = false, left = false, right = false, clear = false; };
    // An item at `b`. `wide`: it uses left and right itself, for its value.
    Item item(const std::string& id, Box b, bool wide = false);
    bool took(Act a);                                // this event is `a`, and nobody has used it yet
    bool pressed(Box b);                             // the mouse button went down in there
    bool dragging(const std::string& id, Box b, float* across);  // the mouse holds it: 0 at the left edge, 1 at the right
    const std::string& focus() const { return focus_; }
    void set_focus(const std::string& id) { focus_ = id; dirty_ = true; follow_ = true; }
    // A part of the screen that scrolls. Returns where its content starts; end_list takes where it ended.
    float begin_list(const std::string& id, Box view);
    void end_list(float bottom);

    bool button(const std::string& id, Box b, const std::string& label, float size, Colour back, Colour ink, Colour back_picked, Colour ink_picked, float radius = 8);
    // What to press, in the terms of what the player last used. Returns its width.
    float hint(float x, float y, Act a, const std::string& what, Colour c);
    bool with_controller() const { return pad_ != SDL_GAMEPAD_TYPE_UNKNOWN; }
    SDL_GamepadType controller() const { return pad_; }

private:
    struct Event { Act act = Act::None; float x = 0, y = 0; };
    struct Placed { std::string id; Box box; std::string list; };
    struct List { Box view; float offset = 0, height = 0; };
    void push(Act a, float x = 0, float y = 0);
    void hold(Act a, bool down);
    void pass(const std::function<void()>& screen);
    void move(Act a);
    void bring_into_view();

    std::deque<Event> events_;
    Event now_;
    bool used_ = false, dirty_ = true, follow_ = false, moved_ = false;
    std::string focus_, held_item_, list_;
    std::vector<Placed> items_;
    std::map<std::string, List> lists_;
    Act held_ = Act::None;
    u64 repeat_at_ = 0;
    int stick_[2] = {};
    float px_ = 0, py_ = 0, scale_ = 1;
    int width_ = 0, height_ = 0;
    SDL_GamepadType pad_ = SDL_GAMEPAD_TYPE_UNKNOWN;
};

// "LB", "Cross", "Left stick right"… for a control of a controller of that make.
std::string button_name(SDL_GamepadType type, SDL_GamepadButton b);

}  // namespace duke::app
