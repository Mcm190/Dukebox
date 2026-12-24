#include "options.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "paths.h"

namespace duke::app {
namespace fs = std::filesystem;

int volume_of(const Settings& s, const char* name, int otherwise, int low, int high) { return std::clamp(s.get_int(name, otherwise), low, high); }

int lines_wanted(const Settings& s) {
    const int n = s.get_int("resolution", 0);
    return n < 240 ? 0 : std::min(n, 5760);
}
float shape_wanted(const Settings& s) {
    float w = 0, h = 0;
    if (std::sscanf(s.get("aspect").c_str(), "%f:%f", &w, &h) != 2 || w <= 0 || h <= 0) return 0;
    if (w == 21 && h == 9) return 64.0f / 27;  // what screens sold as 21:9 really are
    return std::clamp(w / h, 4.0f / 3, 32.0f / 9);
}

static std::vector<std::string> split(const std::string& s, char by) {
    std::vector<std::string> o;
    std::istringstream in(s);
    for (std::string x; std::getline(in, x, by);) if (!x.empty()) o.push_back(x);
    return o;
}
std::vector<Mod> find_mods(const fs::path& folder, const Settings& s) {
    const auto off = split(s.get("mods_off"), '|');
    std::vector<Mod> o;
    std::error_code e;
    for (fs::directory_iterator i(folder, e), end; !e && i != end; i.increment(e))
        if (i->is_directory(e)) {
            const std::string name = str(i->path().filename());
            o.push_back({name, std::find(off.begin(), off.end(), name) == off.end()});
        }
    std::sort(o.begin(), o.end(), [](const Mod& a, const Mod& b) { return a.name < b.name; });
    return o;
}
void switch_mod(Settings& s, const std::string& name, bool on) {
    std::string list;
    for (const std::string& n : split(s.get("mods_off"), '|')) if (n != name) list += n + "|";
    s.set("mods_off", on ? list : list + name);
}

input::Bindings default_controls(const PortInfo& port) {
    input::Bindings b = input::Bindings::defaults();
    if (port.bindings) port.bindings(&b);
    return b;
}
input::Bindings load_controls(const PortInfo& port, const fs::path& data) {
    std::ifstream in(data / "controls.ini", std::ios::binary);
    if (!in) return default_controls(port);
    std::stringstream all;
    all << in.rdbuf();
    return input::Bindings::from_text(all.str());
}
void save_controls(const input::Bindings& b, const fs::path& data) {
    std::ofstream out(data / "controls.ini", std::ios::binary | std::ios::trunc);
    out << b.to_text();
    if (!out.flush()) log("controls.ini can't be written");
}

void set_icon(SDL_Window* window, const PortInfo& port) {
    if (!port.icon_size) return;
    if (SDL_Surface* s = SDL_LoadPNG_IO(SDL_IOFromConstMem(port.icon, port.icon_size), true)) {
        SDL_SetWindowIcon(window, s);
        SDL_DestroySurface(s);
    }
}

}  // namespace duke::app
