// The options: the same panel in the launcher and over the running game. A change counts at once.
#pragma once
#include <dukebox/app.h>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "options.h"
#include "ui.h"

namespace duke::app {

class Menu {
public:
    struct Host {
        std::function<void()> changed;             // a setting has another value
        std::function<void()> controls_changed;    // controls.ini has
        std::function<void()> close;               // the panel should go away
        std::function<void()> quit;                // leave the game; null in the launcher
    };
    Menu(Ui& ui, Settings& settings, const PortInfo& port, std::filesystem::path program, std::filesystem::path data, Host host);
    void open(const std::string& tab);             // "general", "controls", "graphics", "sound", "mods"; empty: the last one
    void draw();
    static const std::vector<std::string>& tabs();

private:
    struct Choice { std::string value, label; };
    void row_box(const std::string& id, float h);
    void heading(const std::string& s);
    void choice(const std::string& name, const std::string& label, const std::vector<Choice>& all, const std::string& otherwise, const std::string& help, bool enabled = true);
    void toggle(const std::string& name, const std::string& label, bool otherwise, const std::string& help) { choice(name, label, {{"false", "Off"}, {"true", "On"}}, otherwise ? "true" : "false", help); }
    void slider(const std::string& name, const std::string& label, int low, int high, int step, int otherwise, const std::string& help);
    bool action(const std::string& id, const std::string& label, const std::string& button, const std::string& help);
    void general();
    void controls();
    void graphics();
    void sound();
    void mods();
    void binding(input::Control c, bool pad, Box cell);
    void listen(input::Control c, bool pad);
    void change(const std::string& name, const std::string& value);
    void help(const std::string& id, const std::string& title, const std::string& text);

    Ui& ui_;
    Settings& settings_;
    const PortInfo& port_;
    std::filesystem::path program_, data_;
    Host host_;
    int tab_ = 0;
    // While drawing: where the next row goes.
    Box list_;
    float y_ = 0;
    std::string help_title_, help_text_;
    input::Bindings controls_;
    std::string listening_;                        // the binding that waits for a button
    u64 listening_until_ = 0;
    bool sure_ = false;                            // "Quit game" was pressed once
    std::vector<Mod> mods_;
};

}  // namespace duke::app
