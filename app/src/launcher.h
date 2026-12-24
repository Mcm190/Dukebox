// The window before the game: choose the disc, change the options, build the game's code, start.
#pragma once
#include <dukebox/app.h>

#include <filesystem>
#include <string>

#include "builder.h"

namespace duke::app {

struct LaunchOptions {
    int width = 1280, height = 720;
    bool in_pixels = false;               // the size was asked for in pixels
    bool fullscreen = false;
    bool straight_on = false;             // build what is missing and start, without the first screen
    bool code_is_elsewhere = false;       // --library: nothing to build
};
enum class Launched { Start, Quit, Failed };
Launched run_launcher(Settings& settings, const PortInfo& port, const GameInfo& game, const Builder& builder, const std::filesystem::path& program,
                      const std::filesystem::path& data, const LaunchOptions& options, std::string* error);

// Every screen as a PNG, without a window: FOLDER/launcher.png, building.png, menu-graphics.png…
bool picture_launcher(Settings& settings, const PortInfo& port, const std::filesystem::path& program, const std::filesystem::path& data, const LaunchOptions& options,
                      const std::filesystem::path& folder, std::string* error);

}  // namespace duke::app
