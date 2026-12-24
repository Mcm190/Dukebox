#include <dukebox/app.h>

#include <algorithm>
#include <charconv>
#include <fstream>

#include "paths.h"

namespace duke::app {

static std::string trimmed(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

void Settings::open(const std::string& file) {
    std::lock_guard l(mutex_);
    file_ = file;
    lines_.clear();
    changed_ = false;
    std::ifstream in(path_of(file), std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        const size_t eq = line.find('=');
        const std::string name = eq == std::string::npos ? "" : trimmed(line.substr(0, eq));
        if (name.empty() || name[0] == '#' || name[0] == ';' || name[0] == '[') lines_.push_back({"", trimmed(line)});
        else lines_.push_back({name, trimmed(line.substr(eq + 1))});
    }
    if (lines_.empty()) lines_.push_back({"", "# What was changed in the menus. Delete a line for its default; edit it only while the game is closed."});
}

void Settings::save() {
    std::lock_guard l(mutex_);
    if (!changed_ || file_.empty()) return;
    const std::filesystem::path file = path_of(file_), fresh = path_of(file_ + ".new");
    std::error_code e;
    {
        std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
        for (auto& i : lines_) out << (i.name.empty() ? i.value : i.name + " = " + i.value) << "\n";
        if (!out.flush()) { log("settings: can't write %s", str(fresh).c_str()); return; }
    }
    std::filesystem::rename(fresh, file, e);  // the old file is whole until the new one is
    if (e) log("settings: %s", e.message().c_str());
    else changed_ = false;
}

std::string Settings::get(const std::string& name, const std::string& otherwise) const {
    std::lock_guard l(mutex_);
    // The last one counts, as when somebody adds a line at the end by hand.
    const auto i = std::find_if(lines_.rbegin(), lines_.rend(), [&](const Line& x) { return x.name == name; });
    return i == lines_.rend() ? otherwise : i->value;
}
bool Settings::get_bool(const std::string& name, bool otherwise) const {
    const std::string v = get(name);
    return v == "true" ? true : v == "false" ? false : otherwise;
}
int Settings::get_int(const std::string& name, int otherwise) const {
    const std::string v = get(name);
    int n = 0;
    return std::from_chars(v.data(), v.data() + v.size(), n).ec == std::errc() ? n : otherwise;
}
void Settings::set(const std::string& name, const std::string& value) {
    std::lock_guard l(mutex_);
    changed_ = true;
    for (auto i = lines_.rbegin(); i != lines_.rend(); ++i) if (i->name == name) { i->value = value; return; }
    lines_.push_back({name, value});
}

}  // namespace duke::app
