// Names for the functions and variables of Microsoft's libraries that are linked into every Xbox game, found by
// signature (XbSymbolDatabase, MIT). The runtime replaces those functions with native code, so it has to know
// where each game has them.
#pragma once
#include <cstdint>
#include <map>
#include <string>

#include "xbe.h"

namespace duke {
struct Symbol { uint32_t addr = 0; bool function = false; int params = 0; };
// Library functions carry their plain name ("D3DDevice_Swap"); `build` gets the Direct3D library's version.
std::map<std::string, Symbol> find_symbols(const Xbe& xbe, int* build);
// Whether the runtime has, or may one day have, a native replacement: calls to these go through its table.
bool replaceable(const std::string& name);
}  // namespace duke
