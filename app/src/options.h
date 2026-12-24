// What the settings mean, for everything that reads them.
#pragma once
#include <dukebox/app.h>

#include <filesystem>
#include <string>
#include <vector>

namespace duke::app {

int lines_wanted(const Settings& s);      // `resolution`: 480, 1080, 2160…; 0: as many as the window has
float shape_wanted(const Settings& s);    // `aspect`: width / height; 0: the window's
int volume_of(const Settings& s, const char* name, int otherwise, int low, int high);

struct Mod { std::string name; bool on = true; };
std::vector<Mod> find_mods(const std::filesystem::path& folder, const Settings& s);  // `mods_off`: names, separated by |
void switch_mod(Settings& s, const std::string& name, bool on);

input::Bindings load_controls(const PortInfo& port, const std::filesystem::path& data);  // controls.ini
input::Bindings default_controls(const PortInfo& port);
void save_controls(const input::Bindings& b, const std::filesystem::path& data);

void set_icon(SDL_Window* window, const PortInfo& port);

}  // namespace duke::app
