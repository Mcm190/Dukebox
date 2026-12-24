// Is this the game, and which of the programs on the disc is it?
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include <filesystem>

namespace duke::app {

// The [game] part of <id>.toml.
struct GameInfo {
    uint64_t code_hash = 0;              // over the sections that hold code: the same game from a differently made dump
    std::vector<std::string> sections;
    std::string prefer;                  // text only in the program wanted, when several share the code
    std::string error;
};
GameInfo load_game_info(const std::filesystem::path& toml);

struct Found {
    enum Kind { Right, Other, Unreadable } kind = Unreadable;
    std::string why;                     // why it can't be read
    std::vector<uint8_t> program;        // the executable
};
Found look_at_disc(const std::string& image, const GameInfo& game);

}  // namespace duke::app
