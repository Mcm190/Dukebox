#include "launcher.h"

#include <SDL3/SDL.h>
#include <dukebox/gpu.h>

#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "menu.h"
#include "paths.h"
#include "ui.h"

namespace duke::app {
namespace fs = std::filesystem;
namespace {

// What the launcher shows and what it knows about the disc. No window in here: picture_launcher() uses it as well.
struct Launcher {
    enum class Disc { None, Checking, Right, Wrong, Unreadable };

    Settings& settings;
    const PortInfo& port;
    Ui ui;
    std::unique_ptr<Menu> menu;
    bool menu_open = false, art = false;
    Disc disc = Disc::None;
    std::string why, problem;                 // why the disc can't be read; why building failed
    BuildProgress* building = nullptr;
    bool ready_before = false;                // the game's code is there: only start it
    enum class Wish { None, Start, Choose, Quit } wish = Wish::None;

    Launcher(Settings& s, const PortInfo& p, const fs::path& program, const fs::path& data) : settings(s), port(p) {
        menu = std::make_unique<Menu>(ui, settings, port, program, data, Menu::Host{[this] { settings.save(); }, nullptr, [this] { menu_open = false; ui.set_focus("start"); }, nullptr});
        const fs::path look = program / "ui";
        ui.theme.load(str(look / "theme.toml"));
        art = ui.canvas.load_backdrop(str(look / "backdrop.png"));
        ui.set_focus("start");
    }
    bool fonts(const fs::path& program, std::string* error) { return ui.canvas.load_fonts(str(program / "ui" / "fonts"), error); }

    void screen() {
        Canvas& c = ui.canvas;
        const Theme& t = ui.theme;
        c.fill(t.ground);
        if (art) c.backdrop();
        if (menu_open) {
            c.box({0, 0, c.width(), c.height()}, {0, 0, 0, 0.62f});
            menu->draw();
            return;
        }
        const float mid = c.width() / 2;
        c.centred({0, 66, c.width(), 84}, t.title.empty() ? port.title : t.title, 76, t.ink, Weight::Bold, 2);
        c.text(24, c.height() - 22, std::string("Dukebox ") + DUKEBOX_VERSION + "  \u00B7  " + port.window + " " + port.version, 13, t.ink);
        if (building) { progress(mid); return; }

        c.centred({0, 156, c.width(), 24}, std::string("Needs ") + port.disc_name, 16, t.ink, Weight::SemiBold, 0.8f);
        struct Entry { const char* id; const char* label; };
        const bool have = disc == Disc::Right || disc == Disc::Checking;
        const Entry entries[] = {{"start", have ? "Start Game" : "Choose Disc"}, {"controls", "Controls"}, {"settings", "Settings"}, {"mods", "Mods"}, {"quit", "Quit"}};
        float y = 212;
        for (const Entry& e : entries) {
            if (ui.button(e.id, {mid - 200, y, 400, 54}, e.label, 26, t.item, t.item_ink, t.picked, t.picked_ink, 12)) {
                const std::string id = e.id;
                if (id == "start") wish = have ? Wish::Start : Wish::Choose;
                else if (id == "quit") wish = Wish::Quit;
                else { menu_open = true; menu->open(id == "settings" ? "graphics" : id); return; }
            }
            y += 64;
        }
        y += 14;
        std::string line;
        const std::string name = str(path_of(settings.get("disc")).filename());
        switch (disc) {
        case Disc::None: line = "Choose an image of your own disc (.iso), or drop it here."; break;
        case Disc::Checking: line = "Looking at " + name + "\u2026"; break;
        case Disc::Right: line = name + (ready_before ? "" : "\nThe game will be built from it once, for this computer."); break;
        case Disc::Wrong: line = name + " is a different game or release."; break;
        case Disc::Unreadable: line = name + " can't be read: " + why + "."; break;
        }
        if (!problem.empty()) line = problem;
        for (const std::string& l : c.wrap(line, 15.5f, 620, Weight::SemiBold)) { c.centred({mid - 330, y, 660, 22}, l, 15.5f, t.ink, Weight::SemiBold, 0.3f); y += 23; }
        if (disc != Disc::None) {
            const Box b{mid - 80, y + 8, 160, 30};
            if (ui.item("change", b).ok) wish = Wish::Choose;
            c.centred(b, "Change disc", 15, t.ink, Weight::SemiBold);
            const float w = c.measure("Change disc", 15, Weight::SemiBold);
            c.box({mid - w / 2, b.bottom() - 4, w, ui.focus() == "change" ? 3.0f : 1.0f}, t.ink, 1);
        }
        ui.hint(c.width() - 104, c.height() - 26, Ui::Act::Ok, "Select", t.ink);
    }

    void progress(float mid) {
        Canvas& c = ui.canvas;
        const Theme& t = ui.theme;
        const Box p{mid - 300, 262, 600, 220};
        c.box(p, t.panel, 14);
        c.text(p.x + 36, p.y + 54, "Building your game", 26, t.accent, Weight::Bold);
        c.text(p.x + 36, p.y + 86, building->text(), 16, t.panel_ink);
        const Box bar{p.x + 36, p.y + 112, p.w - 72, 14};
        const float part = building->fraction;
        c.box(bar, t.panel_ink.fade(0.16f), 7);
        if (part > 0) c.box({bar.x, bar.y, std::max(14.0f, bar.w * part), bar.h}, t.accent, 7);
        c.text(p.x + 36, p.y + 158, "From your disc, for this computer's processor. This happens once.", 14.5f, t.panel_ink.fade(0.75f));
        c.text(p.x + 36, p.y + 180, "Later starts go straight to the game.", 14.5f, t.panel_ink.fade(0.75f));
    }
};

// The picture in the canvas, onto the window.
struct Screen {
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* texture = nullptr;
    int w = 0, h = 0;
    ~Screen() {
        SDL_DestroyTexture(texture);
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
    }
    void show(const Canvas& c) {
        if (w != c.pixel_width() || h != c.pixel_height()) {
            SDL_DestroyTexture(texture);
            w = c.pixel_width(); h = c.pixel_height();
            texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, w, h);
            SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
        }
        SDL_UpdateTexture(texture, nullptr, c.pixels().data(), w * 4);
        again();
    }
    void again() { SDL_RenderClear(renderer); SDL_RenderTexture(renderer, texture, nullptr, nullptr); SDL_RenderPresent(renderer); }
};

struct Answer { std::mutex mutex; std::optional<std::string> file; };  // from the system's file dialog, on any thread
void SDLCALL chosen(void* to, const char* const* files, int) {
    auto* a = static_cast<Answer*>(to);
    if (!files) { log("no file dialog: %s", SDL_GetError()); return; }
    std::lock_guard l(a->mutex);
    if (files[0]) a->file = files[0];
}

}  // namespace

Launched run_launcher(Settings& settings, const PortInfo& port, const GameInfo& game, const Builder& builder, const fs::path& program, const fs::path& data, const LaunchOptions& o, std::string* error) {
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) { *error = SDL_GetError(); return Launched::Failed; }
    if (!game.error.empty()) { *error = game.error; return Launched::Failed; }
    Screen s;
    s.window = SDL_CreateWindow(port.window, o.width, o.height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | (o.fullscreen ? SDL_WINDOW_FULLSCREEN : 0));
    if (!s.window || !(s.renderer = SDL_CreateRenderer(s.window, nullptr))) { *error = std::string("No window: ") + SDL_GetError(); return Launched::Failed; }
    set_icon(s.window, port);
    SDL_SetRenderVSync(s.renderer, 1);
    if (o.in_pixels && !o.fullscreen) {
        const float d = SDL_GetWindowPixelDensity(s.window);
        SDL_SetWindowSize(s.window, int(std::lround(float(o.width) / d)), int(std::lround(float(o.height) / d)));
    }
    static Answer answer;                     // the dialog may answer after the launcher has gone
    Launcher l(settings, port, program, data);
    if (!l.fonts(program, error)) return Launched::Failed;

    // The disc is read on a thread of its own: it may be on something slow.
    struct Look { std::atomic<bool> done{false}; Found found; };
    std::shared_ptr<Look> look;
    auto look_at = [&](const std::string& file) {
        settings.set("disc", file);
        settings.save();
        l.problem.clear();
        l.disc = file.empty() ? Launcher::Disc::None : Launcher::Disc::Checking;
        l.ui.redraw();
        look = file.empty() ? nullptr : std::make_shared<Look>();
        if (look) std::thread([look, file, game] { look->found = look_at_disc(file, game); look->found.program.clear(); look->done = true; }).detach();
    };
    look_at(settings.get("disc"));
    l.ready_before = o.code_is_elsewhere || builder.up_to_date();

    std::unique_ptr<BuildProgress> progress;
    std::thread worker;
    float shown = -1;
    std::string shown_text;
    bool go = o.straight_on, leave_after = false;
    for (;;) {
        SDL_Event e;
        for (bool any = SDL_WaitEventTimeout(&e, 15); any; any = SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_EVENT_QUIT: leave_after = true; break;
            case SDL_EVENT_GAMEPAD_ADDED: SDL_OpenGamepad(e.gdevice.which); l.ui.redraw(); break;
            case SDL_EVENT_DROP_FILE: if (!progress && e.drop.data) { l.menu_open = false; look_at(e.drop.data); } break;
            case SDL_EVENT_WINDOW_EXPOSED: l.ui.redraw(); break;
            case SDL_EVENT_KEY_DOWN:
                if (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT))) SDL_SetWindowFullscreen(s.window, !(SDL_GetWindowFlags(s.window) & SDL_WINDOW_FULLSCREEN));
                break;
            default: break;
            }
            l.ui.event(e, SDL_GetWindowPixelDensity(s.window));
        }
        if (leave_after) {
            // A half-built game is thrown away by the next build; waiting for the compiler would hold the window.
            if (progress && !progress->finished) std::_Exit(0);
            if (worker.joinable()) worker.join();
            settings.save();
            return Launched::Quit;
        }
        {
            std::lock_guard g(answer.mutex);
            if (answer.file) { if (!progress) look_at(*answer.file); answer.file.reset(); }
        }
        if (look && look->done) {
            l.disc = look->found.kind == Found::Right ? Launcher::Disc::Right : look->found.kind == Found::Other ? Launcher::Disc::Wrong : Launcher::Disc::Unreadable;
            l.why = look->found.why;
            look.reset();
            l.ui.redraw();
            if (l.disc != Launcher::Disc::Right) go = false;
        }
        if (progress) {
            if (progress->finished) {
                worker.join();
                l.building = nullptr;
                l.problem = progress->error;
                progress.reset();
                l.ui.redraw();
                if (l.problem.empty()) return Launched::Start;
                l.problem += " (" + str(data / "setup.log") + ")";
            } else if (progress->fraction - shown > 0.002f || progress->text() != shown_text) { shown = progress->fraction; shown_text = progress->text(); l.ui.redraw(); }
        }
        switch (std::exchange(l.wish, Launcher::Wish::None)) {
        case Launcher::Wish::Start: go = true; break;
        case Launcher::Wish::Quit: leave_after = true; break;
        case Launcher::Wish::Choose: {
            static const SDL_DialogFileFilter kinds[] = {{"Xbox disc images", "iso;xiso"}, {"All files", "*"}};
            SDL_ShowOpenFileDialog(chosen, &answer, s.window, kinds, 2, settings.get("disc").empty() ? nullptr : str(path_of(settings.get("disc")).parent_path()).c_str(), false);
            break;
        }
        default: break;
        }
        if (go && l.disc == Launcher::Disc::Right && !progress) {
            go = false;
            settings.save();
            if (o.code_is_elsewhere || builder.up_to_date()) return Launched::Start;
            progress = std::make_unique<BuildProgress>();
            l.building = progress.get();
            l.problem.clear();
            worker = std::thread([&builder, p = progress.get(), file = settings.get("disc")] { builder.build(file, *p); });
            l.ui.redraw();
        }
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(s.window, &w, &h);
        if (l.ui.run(w, h, [&] { l.screen(); })) s.show(l.ui.canvas);
    }
}

bool picture_launcher(Settings& settings, const PortInfo& port, const fs::path& program, const fs::path& data, const LaunchOptions& o, const fs::path& folder, std::string* error) {
    Launcher l(settings, port, program, data);
    if (!l.fonts(program, error)) return false;
    std::error_code e;
    fs::create_directories(folder, e);
    l.disc = settings.get("disc").empty() ? Launcher::Disc::None : Launcher::Disc::Right;
    l.ready_before = true;
    bool fine = true;
    auto take = [&](const std::string& name) {
        l.ui.redraw();
        l.ui.run(o.width, o.height, [&] { l.screen(); });
        gpu::Image m{l.ui.canvas.pixel_width(), l.ui.canvas.pixel_height(), std::vector<u8>(l.ui.canvas.pixels().size() * 4)};
        SDL_memcpy(m.rgba.data(), l.ui.canvas.pixels().data(), m.rgba.size());
        fine &= gpu::write_png(str(folder / (name + ".png")), m);
    };
    take("launcher");
    BuildProgress p;
    p.say("Compiling the game for your PC");
    p.fraction = 0.62f;
    l.building = &p;
    take("building");
    l.building = nullptr;
    l.menu_open = true;
    for (const std::string& t : Menu::tabs()) { l.menu->open(t); take("menu-" + t); }
    if (!fine) *error = "can't write to " + str(folder);
    return fine;
}

}  // namespace duke::app
