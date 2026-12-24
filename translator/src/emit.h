#pragma once
#include <string>

#include "analysis.h"

namespace duke {
// Writes the translated program as `shards` C files, plus the table of functions. False if a file can't be written.
bool emit(Analysis& an, const std::string& dir, int shards);
}
