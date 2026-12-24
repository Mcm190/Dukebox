// Builds the game library on the player's machine from their own disc: the program ships without game code.
#pragma once
#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>

#include <dukebox/app.h>

#include "disc_check.h"

namespace duke::app {

struct BuildProgress {
    std::atomic<float> fraction{0.0f};
    std::atomic<bool> finished{false};
    void say(const std::string& t) { std::lock_guard<std::mutex> l(m_); text_ = t; }
    std::string text() { std::lock_guard<std::mutex> l(m_); return text_; }
    std::string error;  // read once `finished`; empty: it worked

private:
    std::mutex m_;
    std::string text_;
};

// The built library in this process.
DukeGameEntry load_game_library(const std::filesystem::path& file, std::string* error);

class Builder {
public:
    // `program` holds builder/ and <id>.toml; `data` gets gamecode/ and setup.log.
    Builder(const PortInfo& port, std::filesystem::path program, std::filesystem::path data);
    std::filesystem::path library() const;
    bool up_to_date() const;
    // Runs to the end on the calling thread; the outcome is in `p`.
    void build(const std::string& disc, BuildProgress& p) const;

private:
    std::string stamp() const;
    std::string build_steps(const std::string& disc, BuildProgress& p) const;
    const PortInfo& port_;
    std::string library_name_;
    std::filesystem::path builder_, config_, work_, log_;
};

}  // namespace duke::app
