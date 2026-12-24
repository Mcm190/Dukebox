#include "symbols.h"

#include <cstring>

extern "C" {
#include <libXbSymbolDatabase.h>
}

namespace duke {

static std::map<std::string, Symbol>* found;

static void on_symbol(const char*, uint32_t, uint32_t, const char* name, xbaddr addr, uint32_t, uint32_t type, uint32_t, uint32_t params, const XbSDBSymbolParam*) {
    if (addr) found->try_emplace(name, Symbol{addr, type == symbol_function, int(params)});
}

std::map<std::string, Symbol> find_symbols(const Xbe& xbe, int* build) {
    std::map<std::string, Symbol> out;
    found = &out;
    XbSDB_SetOutputMessage([](xb_output_message, const char*) {});
    XbSDB_Scan(xbe.file.data(), on_symbol, true);
    found = nullptr;
    if (build) {
        *build = 0;
        XbSDBLibraryHeader h{};
        h.count = XbSDB_GenerateLibraryFilter(xbe.file.data(), nullptr);
        std::vector<XbSDBLibrary> libs(h.count);
        h.filters = libs.data();
        if (h.count) XbSDB_GenerateLibraryFilter(xbe.file.data(), &h);
        for (auto& l : libs) if (!std::strncmp(l.name, "D3D8", 4)) *build = l.build_version;
    }
    return out;
}

bool replaceable(const std::string& n) {
    for (const char* p : {"D3DDevice_", "D3D_", "D3DResource_", "Direct3D_", "Lock2DSurface", "Lock3DSurface", "Get2DSurfaceDesc", "CMiniport_", "D3DCube", "D3DTexture_Lock", "D3DSurface_Lock", "D3DVolume",
                          "IDirectSound", "DirectSound", "XAudio", "XInput", "XGetDevice", "XInitDevices", "XMV", "XLaunch"})
        if (n.compare(0, std::strlen(p), p) == 0) return true;
    return false;
}

}  // namespace duke
