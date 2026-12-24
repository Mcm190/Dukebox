// Finds the functions of a stripped x86 program: recursive descent from every address known to be code, then
// from what that code points at, then from what is left over between functions.
#pragma once
#include <Zydis/Zydis.h>

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "symbols.h"
#include "xbe.h"

namespace duke {

struct Config {
    std::string id;                                   // short name, used in file names
    std::vector<std::string> sections;                // sections that hold code
    std::vector<std::string> mmio;                    // sections whose code talks to hardware registers
    std::vector<std::pair<uint32_t, uint32_t>> data;  // [from, to) inside code sections: never code
    std::vector<uint32_t> seeds;                      // further function entries
    std::vector<uint32_t> hooks;                      // functions the host may replace: always called through the table
    std::map<std::string, uint32_t> names;            // library functions and variables, for the runtime
    int d3d_build = 0;                                // version of the game's Direct3D library
    std::vector<uint32_t> probes;                     // instructions before which the host is called
    std::string load(const std::string& path);
    // Adds what signatures find in the program; [symbols] in the file wins over them.
    void add_symbols(const Xbe& xbe);
};

struct Insn {
    ZydisDecodedInstruction i;
    ZydisDecodedOperand op[ZYDIS_MAX_OPERAND_COUNT_VISIBLE];
    uint32_t va;
    uint32_t next() const { return va + i.length; }
};

struct Block {
    uint32_t start = 0, end = 0;  // end: address after the last instruction
    std::vector<const Insn*> insns;
    std::vector<uint32_t> succ;   // inside the same function
};

struct Function {
    uint32_t entry = 0;
    std::map<uint32_t, Block> blocks;
};

struct Analysis {
    const Xbe& xbe;
    const Config& cfg;
    ZydisDecoder decoder;
    std::unordered_map<uint32_t, Insn> insns;
    std::unordered_set<uint32_t> bad;                    // does not decode
    std::set<uint32_t> entries;
    std::map<std::string, int> missing_sections;         // called, but not listed as code in the configuration
    std::map<uint32_t, Function> functions;
    std::unordered_map<uint32_t, std::vector<uint32_t>> tables;  // jmp instruction -> targets
    std::vector<uint8_t> covered;                        // per image byte: 1 instruction, 2 jump table
    std::vector<std::string> warnings;

    Analysis(const Xbe& x, const Config& c);
    void run();
    bool is_code(uint32_t va) const;
    bool is_mmio(uint32_t va) const;
    const Insn* insn(uint32_t va);
    // A jump out of the function (to another function's entry).
    bool is_tail(const Function& f, uint32_t target) const { return target != f.entry && entries.count(target); }

private:
    std::vector<uint32_t> work_;
    void add_entry(uint32_t va);
    bool plausible_start(uint32_t va) const;
    bool explore(uint32_t entry, bool speculative, std::vector<uint32_t>* calls);
    void read_table(const Insn& jmp, uint32_t func_start);
    void drain();
    void scan_data();
    void scan_gaps();
    void build(uint32_t entry);
};

}  // namespace duke
