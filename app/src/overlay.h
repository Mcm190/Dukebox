// The menu over the running game. Both stick buttons, F1 or Escape bring it up and put it away. The game goes on
// behind it but no longer sees what is pressed. Drawing happens on a thread of its own, so it never costs the game a
// frame.
#pragma once
#include <SDL3/SDL.h>
#include <dukebox/app.h>

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace duke::app {

class Overlay {
public:
    struct Host { std::function<void()> changed, controls_changed, quit; };  // called by update()
    Overlay(Settings& settings, const PortInfo& port, std::filesystem::path program, std::filesystem::path data, Host host);
    ~Overlay();
    bool event(const SDL_Event& e);        // true: it was for the menu
    void update(SDL_Window* window);       // the window's thread, once per loop
    bool is_open() const { return open_; }

private:
    void work();
    void show(bool on, const SDL_Event* because = nullptr);

    Settings& settings_;
    const PortInfo& port_;
    std::filesystem::path program_, data_;
    Host host_;
    std::atomic<bool> open_{false};
    std::map<SDL_JoystickID, int> sticks_;  // which stick buttons are down: 1 left, 2 right

    std::mutex mutex_;                      // everything below
    std::condition_variable wake_;
    std::deque<SDL_Event> events_;
    int width_ = 0, height_ = 0;
    float density_ = 1;
    bool stop_ = false, fresh_ = false, changed_ = false, controls_ = false, quit_ = false;
    std::thread thread_;                    // last: it uses the rest
};

}  // namespace duke::app
