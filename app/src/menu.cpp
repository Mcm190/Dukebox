#include "menu.h"

#include <algorithm>
#include <cmath>

#include "paths.h"

namespace duke::app {
using input::Binding;
using input::Control;
using input::Source;

const std::vector<std::string>& Menu::tabs() {
    static const std::vector<std::string> t = {"general", "controls", "graphics", "sound", "mods"};
    return t;
}
static const char* const kTabNames[] = {"General", "Controls", "Graphics", "Sound", "Mods"};

Menu::Menu(Ui& ui, Settings& settings, const PortInfo& port, std::filesystem::path program, std::filesystem::path data, Host host)
    : ui_(ui), settings_(settings), port_(port), program_(std::move(program)), data_(std::move(data)), host_(std::move(host)) {}

void Menu::open(const std::string& tab) {
    for (size_t i = 0; i < tabs().size(); i++) if (tabs()[i] == tab) tab_ = int(i);
    controls_ = load_controls(port_, data_);
    mods_ = find_mods(data_ / "mods", settings_);
    listening_.clear();
    sure_ = false;
    ui_.set_focus("");
}

void Menu::change(const std::string& name, const std::string& value) {
    if (settings_.get(name) == value) return;
    settings_.set(name, value);
    if (host_.changed) host_.changed();
}

// ---- rows ----
void Menu::help(const std::string& id, const std::string& title, const std::string& text) {
    if (ui_.focus() == id) { help_title_ = title; help_text_ = text; }
}
void Menu::row_box(const std::string& id, float h) {
    if (ui_.focus() != id) return;
    ui_.canvas.box({list_.x, y_, list_.w - 12, h}, ui_.theme.accent.fade(0.13f), 7);
    ui_.canvas.box({list_.x, y_ + 7, 3, h - 14}, ui_.theme.accent, 1.5f);
}
void Menu::heading(const std::string& s) {
    y_ += 8;
    ui_.canvas.text(list_.x + 14, y_ + 18, s, 12, ui_.theme.panel_ink.fade(0.55f), Weight::SemiBold, 1);
    y_ += 28;
}

void Menu::choice(const std::string& name, const std::string& label, const std::vector<Choice>& all, const std::string& otherwise, const std::string& text, bool enabled) {
    Canvas& c = ui_.canvas;
    const Theme& t = ui_.theme;
    std::string value = settings_.get(name, otherwise);
    int at = -1, usual = 0;
    for (size_t i = 0; i < all.size(); i++) { if (all[i].value == value) at = int(i); if (all[i].value == otherwise) usual = int(i); }
    if (at < 0) at = usual;
    // The choices stand beside the label, on as many lines as they need.
    constexpr float kLabel = 158, kChip = 28;
    const float left = list_.x + kLabel, right = list_.right() - 20;
    std::vector<Box> chips;
    float x = left, y = 9;
    for (auto& i : all) {
        const float w = c.measure(i.label, 13.5f, Weight::SemiBold) + 18;
        if (x + w > right && x > left) { x = left; y += kChip + 4; }
        chips.push_back({x, y_ + y, w, kChip});
        x += w + 2;
    }
    const float h = y + kChip + 9;
    const Ui::Item item = ui_.item(name, {list_.x, y_, list_.w - 12, h}, true);
    row_box(name, h);
    help(name, label, text);
    c.text(list_.x + 14, y_ + 28, label, 15, t.panel_ink.fade(enabled ? 1 : 0.4f), Weight::SemiBold);
    const int n = int(all.size());
    int to = at;
    if (item.right) to = std::min(at + 1, n - 1);
    if (item.left) to = std::max(at - 1, 0);
    if (item.ok) to = (at + 1) % n;
    for (int i = 0; i < n; i++) {
        if (ui_.pressed(chips[size_t(i)])) to = i;
        if (i == at) c.box(chips[size_t(i)], t.accent.fade(enabled ? 1 : 0.35f), 6);
        c.centred(chips[size_t(i)], all[size_t(i)].label, 13.5f, i == at ? t.accent_ink : t.panel_ink.fade(enabled ? 0.7f : 0.3f), Weight::SemiBold);
    }
    if (enabled && to != at) change(name, all[size_t(to)].value);
    y_ += h;
}

void Menu::slider(const std::string& name, const std::string& label, int low, int high, int step, int otherwise, const std::string& text) {
    Canvas& c = ui_.canvas;
    const Theme& t = ui_.theme;
    constexpr float kHeight = 46;
    const int at = std::clamp(settings_.get_int(name, otherwise), low, high);
    const Ui::Item item = ui_.item(name, {list_.x, y_, list_.w - 12, kHeight}, true);
    row_box(name, kHeight);
    help(name, label, text);
    c.text(list_.x + 14, y_ + 28, label, 15, t.panel_ink, Weight::SemiBold);
    const Box track{list_.x + 168, y_ + kHeight / 2 - 3, list_.w - 168 - 90, 6};
    int to = at;
    if (item.right) to = at + step;
    if (item.left) to = at - step;
    float across = 0;
    if (ui_.dragging(name, {track.x, y_ + 8, track.w, kHeight - 16}, &across)) to = low + int(std::lround(across * float(high - low) / float(step))) * step;
    to = std::clamp(to, low, high);
    const float part = float(at - low) / float(high - low);
    c.box(track, t.panel_ink.fade(0.18f), 3);
    c.box({track.x, track.y, track.w * part, track.h}, t.accent, 3);
    c.disc(track.x + track.w * part, track.mid_y(), 8, t.accent);
    const std::string number = std::to_string(at) + " %";
    c.text(list_.right() - 24 - c.measure(number, 14, Weight::SemiBold), y_ + 28, number, 14, t.panel_ink, Weight::SemiBold);
    if (to != at) change(name, std::to_string(to));
    y_ += kHeight;
}

bool Menu::action(const std::string& id, const std::string& label, const std::string& button, const std::string& text) {
    Canvas& c = ui_.canvas;
    const Theme& t = ui_.theme;
    constexpr float kHeight = 46;
    const Ui::Item item = ui_.item(id, {list_.x, y_, list_.w - 12, kHeight});
    row_box(id, kHeight);
    help(id, label, text);
    c.text(list_.x + 14, y_ + 28, c.shorten(label, 15, list_.w - 170, Weight::SemiBold), 15, t.panel_ink, Weight::SemiBold);
    const float w = c.measure(button, 13.5f, Weight::SemiBold) + 26;
    const Box b{list_.right() - 24 - w, y_ + 9, w, 28};
    c.box(b, item.focus ? t.accent : t.panel_ink.fade(0.14f), 6);
    c.centred(b, button, 13.5f, item.focus ? t.accent_ink : t.panel_ink, Weight::SemiBold);
    y_ += kHeight;
    return item.ok;
}

// ---- the panel ----
void Menu::draw() {
    Canvas& c = ui_.canvas;
    const Theme& t = ui_.theme;
    const int count = int(tabs().size());
    if (listening_.empty()) {
        const int step = ui_.took(Ui::Act::NextTab) ? 1 : ui_.took(Ui::Act::PreviousTab) ? count - 1 : 0;
        if (step) open(tabs()[size_t((tab_ + step) % count)]);
        if (ui_.took(Ui::Act::Back)) { host_.close(); return; }
    } else if (SDL_GetTicks() > listening_until_) {
        listening_.clear();
    }

    const float w = std::min(c.width() - 48, 1040.0f), h = std::min(c.height() - 48, 640.0f);
    const Box p{(c.width() - w) / 2, (c.height() - h) / 2, w, h};
    c.box(p, t.panel, 14);

    // Tabs
    float x = p.x + 22;
    const float mid = p.y + 30;
    x += ui_.hint(x, mid, Ui::Act::PreviousTab, "", t.panel_ink.fade(0.6f)) + 8;
    for (int i = 0; i < count; i++) {
        const float tw = c.measure(kTabNames[i], 16, Weight::SemiBold) + 30;
        const Box b{x, p.y + 10, tw, 40};
        if (ui_.pressed(b) && i != tab_) open(tabs()[size_t(i)]);
        const bool on = i == tab_;
        c.centred(b, kTabNames[i], 16, on ? t.accent : t.panel_ink.fade(0.65f), Weight::SemiBold);
        if (on) c.box({b.x + 10, p.y + 52, tw - 20, 3}, t.accent, 1.5f);
        x += tw;
    }
    ui_.hint(x + 8, mid, Ui::Act::NextTab, "", t.panel_ink.fade(0.6f));
    const Box close{p.right() - 48, p.y + 14, 32, 32};
    if (ui_.pressed(close)) { host_.close(); return; }
    for (float d : {-1.0f, 1.0f}) c.line(close.mid_x() - 6, close.mid_y() - 6 * d, close.mid_x() + 6, close.mid_y() + 6 * d, 2, t.panel_ink.fade(0.8f));
    c.box({p.x, p.y + 55, p.w, 1}, t.panel_ink.fade(0.13f));

    // Rows on the left, what they mean on the right
    help_title_.clear();
    help_text_.clear();
    const float split = p.x + std::floor(p.w * 0.655f), top = p.y + 56, foot = p.bottom() - 46;
    list_ = {p.x + 12, top + 8, split - p.x - 20, foot - top - 14};
    y_ = ui_.begin_list(tabs()[size_t(tab_)], list_);
    switch (tab_) {
    case 0: general(); break;
    case 1: controls(); break;
    case 2: graphics(); break;
    case 3: sound(); break;
    default: mods(); break;
    }
    ui_.end_list(y_ + 6);
    c.box({split, top, 1, foot - top}, t.panel_ink.fade(0.13f));
    c.box({p.x, foot, p.w, 1}, t.panel_ink.fade(0.13f));
    const Box side{split + 22, top + 20, p.right() - split - 44, foot - top - 40};
    c.clip(&side);
    float y = side.y + 18;
    c.text(side.x, y, help_title_, 18, t.panel_ink, Weight::Bold);
    y += 30;
    for (const std::string& line : c.wrap(help_text_, 14.5f, side.w)) { c.text(side.x, y, line, 14.5f, t.panel_ink.fade(0.78f)); y += line.empty() ? 10 : 21; }
    c.clip(nullptr);

    // What the buttons do
    const float fy = foot + 23;
    x = p.x + 24;
    const Colour dim = t.panel_ink.fade(0.72f);
    if (!listening_.empty()) c.text(x, fy + 5, "Press a button or key.  Esc: leave it as it was", 14, t.accent, Weight::SemiBold);
    else {
        x += ui_.hint(x, fy, Ui::Act::Left, "Change", dim) + 22;
        x += ui_.hint(x, fy, Ui::Act::Ok, "Select", dim) + 22;
        if (tab_ == 1) x += ui_.hint(x, fy, Ui::Act::Clear, "Clear", dim) + 22;
        ui_.hint(x, fy, Ui::Act::Back, host_.quit ? "Back to the game" : "Back", dim);
    }
    if (host_.quit) {
        const std::string label = sure_ ? "Press again to quit" : "Quit game";
        const float bw = c.measure(label, 14, Weight::SemiBold, 0.5f) + 32;
        const Colour red{0.86f, 0.16f, 0.17f};
        const bool pressed = ui_.button("quit", {p.right() - 20 - bw, foot + 8, bw, 30}, label, 14, sure_ ? red : t.panel_ink.fade(0.12f), t.panel_ink, red, {1, 1, 1}, 7);
        if (ui_.focus() != "quit") sure_ = false;
        if (pressed) { if (sure_) host_.quit(); else sure_ = true; }
    }
}

void Menu::general() {
    toggle("fullscreen", "Fullscreen", false, "Alt+Enter or F11 switches at any time.");
    toggle("show_fps", "FPS counter", false, "Pictures a second and the game's speed, in the corner.");
    slider("rumble", "Rumble", 0, 100, 10, 100, "How strongly the controller shakes when the game asks for it.");
    choice("frame_timing", "Frame timing", {{"display", "Match display"}, {"exact", "Exact 59.94 Hz"}}, "display",
           "The console showed 59.94 pictures a second. Match display runs at your screen's rate when that is within half a percent, so that every refresh gets a new picture.\n\nExact keeps the console's pace. A 60 Hz screen then shows one picture twice every 17 seconds or so.");
    if (!port_.cheats.empty()) heading("CHEATS");
    for (const Cheat& c : port_.cheats) toggle(c.name, c.label, false, c.help);
    heading("THIS PROGRAM");
    if (action("readme", "Read me", "Open", std::string(port_.window) + " " + port_.version + "\nMade with Dukebox " DUKEBOX_VERSION ", a toolchain that turns original Xbox games into native programs.\n\nThe game's code was built on this computer from your own disc.")) {
        std::error_code e;
        const auto file = program_ / "README.md";
        SDL_OpenURL(std::filesystem::exists(file, e) ? ("file://" + str(file)).c_str() : port_.homepage);
    }
    if (action("data", "Saves and settings", "Open folder", "Where this game keeps its saves, settings and logs:\n\n" + str(data_))) SDL_OpenURL(("file://" + str(data_)).c_str());
}

void Menu::graphics() {
    const bool wide = port_.widescreen;
    const float shape = wide ? shape_wanted(settings_) : 4.0f / 3;
    const int lines = lines_wanted(settings_);
    std::string now = "\n\nNow: as large as the window.";
    if (lines) now = "\n\nNow: " + std::to_string(int(std::lround(float(lines) * (shape > 0 ? shape : 16.0f / 9) / 2)) * 2) + " x " + std::to_string(lines) + (shape > 0 ? "." : " in a 16:9 window.");
    choice("resolution", "Resolution", {{"window", "Match window"}, {"480", "480p"}, {"720", "720p"}, {"1080", "1080p"}, {"1440", "1440p"}, {"2160", "4K"}, {"4320", "8K"}}, "window",
           "How finely the game is drawn. Match window uses every pixel you have; 480p is what the console drew.\n\nMore than your screen shows makes edges smoother and needs a faster graphics card." + now);
    choice("aspect", "Aspect ratio", {{"window", "Fit window"}, {"4:3", "4:3"}, {"16:10", "16:10"}, {"16:9", "16:9"}, {"21:9", "21:9"}, {"32:9", "32:9"}}, wide ? "window" : "4:3",
           wide ? "Fit window widens the view to whatever shape the window or screen has, up to 32:9.\n\n4:3 is the console's picture. The others keep their shape, with black bars where they don't fit.\n\nNothing is stretched: a wider picture shows more of the game."
                : "This game keeps the console's 4:3 picture.", wide);
    if (port_.hud_edges)
        choice("hud_layout", "HUD position", {{"center", "Centred"}, {"edges", "At the edges"}}, "center",
               "On a picture wider than 4:3: Centred keeps the time, money and gear where the console had them. At the edges moves them out to the sides of the screen.", wide && !(shape > 0 && shape < 1.34f));
    choice("fps", "Frame rate", {{"auto", "Auto"}, {"60", "60"}, {"120", "120"}}, "auto",
           "The game itself runs at 60. At 120, a picture is made between every two of them from how everything moved, which adds about one frame of delay.\n\nAuto does that on screens faster than 100 Hz.");
    if (port_.draw_distance)
        choice("draw_distance", "Draw distance", {{"1", "Original"}, {"2", "2x"}, {"3", "3x"}}, "1", "How far away the city is drawn. Traffic and people appear where they always did.");
    choice("filtering", "Texture filter", {{"original", "Original"}, {"16", "Sharp (16x)"}}, "16", "Sharp keeps roads and walls clear when seen at a slant. It costs next to nothing.");
    choice("flat_art", "Menu artwork", {{"original", "Original"}, {"smooth", "Smooth"}}, "smooth", "The game's menus, letters and HUD were drawn for the console's 640 x 480 pixels. Smooth rounds off their steps on finer pictures. Original shows every pixel as a block.");
#ifdef _WIN32
    choice("present_with", "Shown with", {{"vulkan", "Vulkan"}, {"d3d12", "DirectX 12"}}, "vulkan", "What puts the finished pictures on the screen. The game is drawn with Vulkan either way; DirectX 12 can work better with variable refresh rates, overlays and capture programs, but it adds a copy and a wait to every picture: on a slow PC, stay with Vulkan.\n\nCounts from the next start of the game.");
#endif
    toggle("vsync", "V-Sync", true, "On: each picture is shown whole. Off: a little less delay, but the picture may tear.");
}

void Menu::sound() {
    slider("volume", "Volume", 0, 100, 5, 100, "Of everything the game plays.");
    slider("music", "Music", 0, 300, 10, port_.music_volume, "Of the music and the films, next to everything else. 100 % is how loud the game itself plays them.");
    choice("speakers", "Speakers", {{"auto", "Auto"}, {"stereo", "Stereo"}, {"5.1", "5.1"}}, "auto",
           "5.1 is the console's surround mix, as it came out of its digital output. Auto uses it when Windows or Linux says that the sound device has six channels or more.\n\nCounts from the next start of the game.");
    toggle("reverb", "Reverb", true, "The echo that the console's sound chip added in tunnels and halls.");
    choice("clip", "Loud sounds", {{"hard", "As on console"}, {"soft", "Softened"}}, "soft", "When too much plays at once, the console's mix is cut off, which crackles. Softened rounds the peaks off instead.");
}

void Menu::mods() {
    static const std::string later = "\n\nCounts from the next start of the game.";
    toggle("texture_pack", "Texture pack", false, "Shows the PNG pictures in the textures folder in place of the game's own." + later);
    toggle("dump_textures", "Save textures", false, "Writes the textures the game uses to the texture_dump folder. Edit one, keep its name, and put it into the textures folder." + later);
    auto folder = [&](const char* id, const char* label, const char* name, const std::string& text) {
        if (!action(id, label, "Open folder", text)) return;
        std::error_code e;
        std::filesystem::create_directories(data_ / name, e);
        SDL_OpenURL(("file://" + str(data_ / name)).c_str());
    };
    folder("textures_folder", "Textures", "textures", str(data_ / "textures"));
    folder("mods_folder", "Mods", "mods", "Each folder in here is a mod. Its files take the place of the files with the same path on the disc.\n\n" + str(data_ / "mods"));
    if (mods_.empty()) return;
    heading("INSTALLED MODS");
    for (Mod& m : mods_)
        if (action("mod " + m.name, m.name, m.on ? "On" : "Off", "Switches this mod on or off." + later)) {
            m.on = !m.on;
            switch_mod(settings_, m.name, m.on);
            if (host_.changed) host_.changed();
        }
}

// ---- controls ----
static std::string readable(const Binding& b, SDL_GamepadType type) {
    const bool ps = type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5;
    switch (b.source) {
    case Source::Key: return b.code;
    case Source::Mouse: return b.code == "x1" ? "Mouse 4" : b.code == "x2" ? "Mouse 5" : "Mouse " + b.code;
    case Source::Button: return button_name(type, SDL_GetGamepadButtonFromString(b.code.c_str()));
    case Source::Axis:
        if (b.code == "lefttrigger") return ps ? "L2" : "LT";
        if (b.code == "righttrigger") return ps ? "R2" : "RT";
        return std::string(b.code.rfind("left", 0) == 0 ? "Left stick " : "Right stick ") + (b.code.back() == 'x' ? b.sign < 0 ? "left" : "right" : b.sign < 0 ? "up" : "down");
    default: return "";
    }
}

void Menu::listen(Control c, bool pad) {
    listening_ = std::string(pad ? "pad " : "key ") + input::name(c);
    listening_until_ = SDL_GetTicks() + 8000;
    ui_.grab = [this, c, pad](const SDL_Event& e) {
        if (listening_.empty()) return false;
        Binding b;
        bool stop = false;
        switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
            if (e.key.repeat) return true;
            if (e.key.key == SDLK_ESCAPE) stop = true;
            else if (!pad) b = {Source::Key, SDL_GetScancodeName(e.key.scancode), 1};
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN: {
            static const char* const names[] = {"", "left", "middle", "right", "x1", "x2"};
            if (pad) stop = true;
            else if (e.button.button >= 1 && e.button.button <= 5) b = {Source::Mouse, names[e.button.button], 1};
            break;
        }
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            if (!pad) stop = true;
            else if (const char* n = SDL_GetGamepadStringForButton(SDL_GamepadButton(e.gbutton.button))) b = {Source::Button, n, 1};
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (pad && std::abs(int(e.gaxis.value)) > 22000)
                if (const char* n = SDL_GetGamepadStringForAxis(SDL_GamepadAxis(e.gaxis.axis))) b = {Source::Axis, n, e.gaxis.value < 0 ? -1 : 1};
            break;
        case SDL_EVENT_KEY_UP: case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_WHEEL: case SDL_EVENT_GAMEPAD_BUTTON_UP: return true;
        default: return false;
        }
        if (b.bound() && !b.code.empty()) {
            auto& slots = (pad ? controls_.gamepad : controls_.keyboard)[c];
            if (!(slots[0] == b)) { slots[1] = slots[0]; slots[0] = b; }  // the newest first, the one before it stays
            save_controls(controls_, data_);
            if (host_.controls_changed) host_.controls_changed();
            stop = true;
        }
        if (stop) {
            listening_.clear();
            ui_.reset();
        }
        return true;
    };
}

void Menu::binding(Control c, bool pad, Box cell) {
    const std::string id = std::string(pad ? "pad " : "key ") + input::name(c);
    const Theme& t = ui_.theme;
    auto& slots = (pad ? controls_.gamepad : controls_.keyboard)[c];
    const Ui::Item item = ui_.item(id, cell);
    const bool waiting = listening_ == id;
    ui_.canvas.box(cell, waiting ? t.accent : item.focus ? t.accent.fade(0.25f) : t.panel_ink.fade(0.07f), 6);
    if (item.focus && !waiting) ui_.canvas.outline(cell, t.accent, 1.5f, 6);
    std::string s = readable(slots[0], ui_.controller());
    if (const std::string two = readable(slots[1], ui_.controller()); !two.empty()) s += (s.empty() ? "" : ", ") + two;
    if (waiting) s = "Press\u2026";
    ui_.canvas.centred(cell, ui_.canvas.shorten(s.empty() ? "\u2013" : s, 13, cell.w - 14, Weight::SemiBold), 13, waiting ? t.accent_ink : t.panel_ink.fade(s.empty() ? 0.4f : 1), Weight::SemiBold);
    help(id, port_.controls[c] ? port_.controls[c] : input::name(c),
         std::string("Xbox: ") + input::name(c) + "\n\n" + (pad ? "Select, then press a button or push a stick on your controller." : "Select, then press a key or a mouse button.") + " The one it had stays as the second.\n\nClear takes both away.");
    if (item.ok && !waiting) listen(c, pad);
    if (item.clear && (slots[0].bound() || slots[1].bound())) {
        slots = {};
        save_controls(controls_, data_);
        if (host_.controls_changed) host_.controls_changed();
    }
}

void Menu::controls() {
    std::vector<Choice> ways = {{"off", "Off"}};
    if (port_.mouse_steering) ways.push_back({"steer", "Steering"});
    ways.push_back({"look", "Right stick"});
    choice("mouse", "Mouse movement", ways, "off", "What moving the mouse does in the game. Its buttons can be chosen below in any case.");
    if (settings_.get("mouse", "off") != "off") slider("mouse_speed", "Mouse speed", 10, 200, 10, 100, "How far a movement of the mouse goes.");
    slider("deadzone", "Stick dead zone", 0, 40, 2, 12, "How far a stick has to move before it counts. Raise it if the game steers by itself.");
    Canvas& c = ui_.canvas;
    const float cell = (list_.w - 12 - 190) / 2;
    y_ += 8;
    const Colour dim = ui_.theme.panel_ink.fade(0.55f);
    c.text(list_.x + 14, y_ + 18, "CONTROL", 12, dim, Weight::SemiBold, 1);
    c.centred({list_.x + 184, y_ + 4, cell, 20}, "KEYBOARD, MOUSE", 12, dim, Weight::SemiBold, 1);
    c.centred({list_.x + 190 + cell, y_ + 4, cell, 20}, "CONTROLLER", 12, dim, Weight::SemiBold, 1);
    y_ += 30;
    // What the game's own words name first, then the rest of the pad.
    for (int named = 1; named >= 0; named--)
        for (int i = 0; i < input::kControls; i++) {
            const Control k = Control(i);
            if ((port_.controls[i] != nullptr) != (named == 1)) continue;
            c.text(list_.x + 14, y_ + 23, port_.controls[i] ? port_.controls[i] : input::name(k), 14.5f, ui_.theme.panel_ink, Weight::SemiBold);
            binding(k, false, {list_.x + 184, y_ + 2, cell - 4, 30});
            binding(k, true, {list_.x + 190 + cell, y_ + 2, cell - 4, 30});
            y_ += 36;
        }
    y_ += 8;
    if (action("defaults", "All controls", "Reset", "Puts every key and button back to how it came.")) {
        controls_ = default_controls(port_);
        save_controls(controls_, data_);
        if (host_.controls_changed) host_.controls_changed();
    }
}

}  // namespace duke::app
