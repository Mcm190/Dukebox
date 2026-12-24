// dukebox-translate: turns an original Xbox executable into C source.
//
//   dukebox-translate GAME.xbe --config game.toml --out DIR [--shards N]   write DIR/game_NN.c and DIR/game_table.c
//   dukebox-translate GAME.xbe --config game.toml --info                    what was found, without writing anything
//   dukebox-translate GAME.xbe --config game.toml --symbols                 library functions found in it
//   dukebox-translate GAME.xbe --config game.toml --census                  instruction use by section
//   dukebox-translate GAME.xbe --config game.toml --list ADDR               one function, disassembled
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

#include "analysis.h"
#include "emit.h"

using namespace duke;

int main(int argc, char** argv) {
    std::string xbe_path, cfg_path, out;
    int shards = 64;
    bool info = false, symbols = false, census = false;
    uint32_t list = 0;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto val = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--config") cfg_path = val();
        else if (a == "--out") out = val();
        else if (a == "--shards") shards = std::max(1, std::atoi(val().c_str()));
        else if (a == "--info") info = true;
        else if (a == "--symbols") symbols = true;
        else if (a == "--census") census = true;
        else if (a == "--list") list = uint32_t(std::strtoul(val().c_str(), nullptr, 16));
        else xbe_path = a;
    }
    if (xbe_path.empty() || cfg_path.empty() || (out.empty() && !info && !census && !list && !symbols)) {
        std::fprintf(stderr, "usage: dukebox-translate GAME.xbe --config game.toml (--out DIR [--shards N] | --info | --census | --list ADDR)\n");
        return 2;
    }
    std::ifstream f(std::filesystem::path(reinterpret_cast<const char8_t*>(xbe_path.c_str())), std::ios::binary);
    if (!f) { std::fprintf(stderr, "can't open %s\n", xbe_path.c_str()); return 2; }
    Xbe xbe;
    if (std::string e = xbe.load({std::istreambuf_iterator<char>(f), {}}); !e.empty()) { std::fprintf(stderr, "%s: %s\n", xbe_path.c_str(), e.c_str()); return 3; }
    Config cfg;
    if (std::string e = cfg.load(cfg_path); !e.empty()) { std::fprintf(stderr, "%s: %s\n", cfg_path.c_str(), e.c_str()); return 2; }
    cfg.add_symbols(xbe);
    if (symbols) {
        std::printf("Direct3D %d\n", cfg.d3d_build);
        for (auto& [n, a] : cfg.names) std::printf("%08X %s\n", a, n.c_str());
        return 0;
    }
    Analysis an(xbe, cfg);
    an.run();
    size_t code = 0, total = 0;
    for (auto& s : xbe.sections)
        if (an.is_code(s.va))
            for (uint32_t a = s.va; a < s.va + s.raw_size && a < s.va + s.vsize; a++) { total++; code += an.covered[a - xbe.base] != 0; }
    std::printf("%s: %zu functions, %zu instructions, %zu of %zu code bytes (%.1f%%), code hash %016llX\n", cfg.id.c_str(), an.functions.size(),
                an.insns.size(), code, total, 100.0 * double(code) / double(std::max<size_t>(1, total)), (unsigned long long)xbe.code_hash(cfg.sections));
    for (auto& [n, k] : an.missing_sections) std::fprintf(stderr, "warning: section %s is called %d times but is not listed under [code] sections\n", n.c_str(), k);
    if (info) {
        for (auto& w : an.warnings) std::printf("  %s\n", w.c_str());
        for (auto& s : xbe.sections) {
            if (!an.is_code(s.va)) continue;
            uint32_t from = 0;
            const uint32_t end = s.va + std::min(s.raw_size, s.vsize);
            for (uint32_t a = s.va; a <= end; a++) {
                const bool hole = a < end && an.is_code(a) && !an.covered[a - xbe.base] && xbe.u8(a) != 0xCC && xbe.u8(a) != 0x90;
                if (hole && !from) from = a;
                if (!hole && from) { if (a - from > 8) std::printf("  not reached: %08X-%08X (%u bytes, %s)\n", from, a, a - from, s.name.c_str()); from = 0; }
            }
        }
    }
    if (info) {  // code that several functions contain: usually a wrong entry inside a function
        std::map<uint32_t, int> times;
        for (auto& [a, f] : an.functions)
            for (auto& [x, b] : f.blocks) times[x]++;
        std::vector<std::pair<size_t, uint32_t>> dup;
        for (auto& [a, f] : an.functions) {
            size_t n = 0;
            for (auto& [x, b] : f.blocks) if (times[x] > 1) n += b.insns.size();
            if (n) dup.push_back({n, a});
        }
        std::sort(dup.rbegin(), dup.rend());
        std::printf("  %zu functions share code with others\n", dup.size());
        for (size_t i = 0; i < dup.size() && i < 12; i++) std::printf("    %08X: %zu shared instructions\n", dup[i].second, dup[i].first);
    }
    if (census) {
        std::map<std::string, std::map<std::string, int>> n;
        for (auto& [va, i] : an.insns)
            if (an.covered[va - xbe.base] == 1) {
                const char* m = ZydisMnemonicGetString(i.i.mnemonic);
                n[m][xbe.section_at(va)->name]++;
            }
        for (auto& [m, by] : n) {
            std::printf("%-10s", m.c_str());
            for (auto& [s, k] : by) std::printf(" %s:%d", s.c_str(), k);
            std::printf("\n");
        }
    }
    if (list) {
        ZydisFormatter fm;
        ZydisFormatterInit(&fm, ZYDIS_FORMATTER_STYLE_INTEL);
        auto it = an.functions.upper_bound(list);
        if (it == an.functions.begin()) return 1;
        --it;
        std::printf("function %08X\n", it->first);
        for (auto& [a, b] : it->second.blocks) {
            std::printf("%08X:\n", a);
            for (auto* i : b.insns) {
                char t[256];
                ZydisFormatterFormatInstruction(&fm, &i->i, i->op, i->i.operand_count_visible, t, sizeof t, i->va, nullptr);
                std::printf("  %08X  %s\n", i->va, t);
            }
        }
    }
    if (!out.empty()) return emit(an, out, shards) ? 0 : 1;
    return 0;
}
