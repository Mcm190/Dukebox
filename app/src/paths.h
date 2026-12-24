// Text and file names. Text is UTF-8 everywhere in the program; a path is whatever the system uses.
#pragma once
#include <filesystem>
#include <string>

namespace duke::app {

inline std::string str(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return {s.begin(), s.end()};
}
inline std::filesystem::path path_of(const std::string& text) { return std::u8string(text.begin(), text.end()); }

}  // namespace duke::app
