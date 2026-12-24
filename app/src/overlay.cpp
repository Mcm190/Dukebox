#include "overlay.h"

#include <dukebox/gpu.h>

#include <chrono>
#include <utility>

#include "menu.h"
#include "paths.h"
#include "ui.h"

namespace duke::app {

Overlay::Overlay(Settings& settings, const PortInfo& port, std::filesystem::path program, std::filesystem::path data, Host host)
    : settings_(settings), port_(port), program_(std::move(program)), data_(std::move(data)), host_(std::move(host)), thread_([this] { work(); }) {}

Overlay::~Overlay() {
    { std::lock_guard l(mutex_); stop_ = true; }
    wake_.notify_all();
    thread_.join();
}

void Overlay::show(bool on, const SDL_Event* because) {
    std::lock_guard l(mutex_);
    open_ = on;
    events_.clear();
    if (on && because) events_.push_back(*because);  // so that the menu speaks of the device it was opened with
    input::settings.blocked = on;
    if (on) fresh_ = true;
    else gpu::set_overlay(0, {}, 0, 0);     // under the lock, or a picture that is just being made would come after it
    wake_.notify_all();
}

bool Overlay::event(const SDL_Event& e) {
    bool both = false;
    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        const int stick = e.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_STICK ? 1 : e.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK ? 2 : 0;
        int& down = sticks_[e.gbutton.which];
        const int before = down;
        down = e.gbutton.down ? down | stick : down & ~stick;
        both = down == 3 && before != 3;
    }
    const bool key = e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat;
    if (both || (key && e.key.key == SDLK_F1) || (key && e.key.key == SDLK_ESCAPE && !open_)) { show(!open_, both ? &e : nullptr); return true; }
    if (!open_) return false;
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        std::lock_guard l(mutex_);
        if (events_.size() < 1000) events_.push_back(e);
        wake_.notify_all();
        return true;
    }
    default: return false;
    }
}

void Overlay::update(SDL_Window* window) {
    bool changed, controls, quit;
    {
        std::lock_guard l(mutex_);
        SDL_GetWindowSizeInPixels(window, &width_, &height_);
        density_ = SDL_GetWindowPixelDensity(window);
        changed = std::exchange(changed_, false);
        controls = std::exchange(controls_, false);
        quit = std::exchange(quit_, false);
    }
    if (changed && host_.changed) host_.changed();
    if (controls && host_.controls_changed) host_.controls_changed();
    if (quit && host_.quit) host_.quit();
}

void Overlay::work() {
    std::unique_ptr<Ui> ui;                 // made the first time it is needed
    std::unique_ptr<Menu> menu;
    std::unique_lock l(mutex_);
    while (!stop_) {
        if (!open_) { wake_.wait(l); continue; }
        std::deque<SDL_Event> events;
        events.swap(events_);
        const bool fresh = std::exchange(fresh_, false);
        const int w = width_, h = height_;
        const float density = density_;
        l.unlock();
        if (!ui) {
            ui = std::make_unique<Ui>();
            ui->theme.load(str(program_ / "ui" / "theme.toml"));
            std::string e;
            if (!ui->canvas.load_fonts(str(program_ / "ui" / "fonts"), &e)) log("menu: %s", e.c_str());
            auto note = [this](bool Overlay::*what) { return [this, what] { std::lock_guard g(mutex_); this->*what = true; }; };
            menu = std::make_unique<Menu>(*ui, settings_, port_, program_, data_, Menu::Host{note(&Overlay::changed_), note(&Overlay::controls_), [this] { show(false); }, note(&Overlay::quit_)});
        }
        if (fresh) { ui->reset(); menu->open(""); }
        for (const SDL_Event& e : events) ui->event(e, density);
        const bool drawn = ui->run(w, h, [&] {
            ui->canvas.box({0, 0, ui->canvas.width(), ui->canvas.height()}, {0, 0, 0, 0.35f});
            if (open_) menu->draw();
        });
        std::vector<u32> picture;
        if (drawn) picture = ui->canvas.pixels();
        l.lock();
        if (drawn && open_ && !stop_) gpu::set_overlay(0, std::move(picture), w, h);
        if (events_.empty() && !fresh_ && !stop_) wake_.wait_for(l, std::chrono::milliseconds(12));
    }
}

}  // namespace duke::app
