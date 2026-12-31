#include "analysis.h"

#include <algorithm>
#include <cstdio>
#include <toml++/toml.hpp>

namespace duke {

std::string Config::load(const std::string& path) {
    try {
        toml::table t = toml::parse_file(path);
        id = t["game"]["id"].value_or(std::string("game"));
        auto strings = [&](const char* k, std::vector<std::string>& out) {
            if (auto* a = t["code"][k].as_array())
                for (auto& v : *a) out.push_back(v.value_or(std::string()));
        };
        auto addrs = [&](const char* k, std::vector<uint32_t>& out) {
            if (auto* a = t["code"][k].as_array())
                for (auto& v : *a) out.push_back(uint32_t(v.value_or(int64_t(0))));
        };
        strings("sections", sections);
        strings("mmio", mmio);
        addrs("seeds", seeds);
        addrs("hooks", hooks);
        addrs("probes", probes);
        if (auto* a = t["symbols"].as_table())
            for (auto& [k, v] : *a) names[std::string(k.str())] = uint32_t(v.value_or(int64_t(0)));
        if (auto* a = t["code"]["data"].as_array())
            for (auto& v : *a)
                if (auto* p = v.as_array(); p && p->size() == 2)
                    data.push_back({uint32_t((*p)[0].value_or(int64_t(0))), uint32_t((*p)[1].value_or(int64_t(0)))});
    } catch (const toml::parse_error& e) {
        return std::string(e.description());
    }
    return sections.empty() ? "no [code] sections" : "";
}

void Config::add_symbols(const Xbe& xbe) {
    for (auto& [n, s] : find_symbols(xbe, &d3d_build)) names.try_emplace(n, s.addr);
    for (auto& [n, a] : names) if (a && replaceable(n) && std::find(hooks.begin(), hooks.end(), a) == hooks.end()) hooks.push_back(a);
    // Signatures of variables are named like functions; only code can be called.
    std::erase_if(hooks, [&](uint32_t a) {
        const XbeSection* s = xbe.section_at(a);
        if (!s || std::find(sections.begin(), sections.end(), s->name) == sections.end()) return true;
        for (auto& d : data) if (a >= d.first && a < d.second) return true;
        return false;
    });
    std::sort(hooks.begin(), hooks.end());
}

Analysis::Analysis(const Xbe& x, const Config& c) : xbe(x), cfg(c) {
    ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    covered.assign(x.image.size(), 0);
}

bool Analysis::is_code(uint32_t va) const {
    const XbeSection* s = xbe.section_at(va);
    if (!s || va >= s->va + s->raw_size) return false;
    if (std::find(cfg.sections.begin(), cfg.sections.end(), s->name) == cfg.sections.end()) return false;
    for (auto& d : cfg.data)
        if (va >= d.first && va < d.second) return false;
    return true;
}

bool Analysis::is_mmio(uint32_t va) const {
    const XbeSection* s = xbe.section_at(va);
    return s && std::find(cfg.mmio.begin(), cfg.mmio.end(), s->name) != cfg.mmio.end();
}

const Insn* Analysis::insn(uint32_t va) {
    if (auto it = insns.find(va); it != insns.end()) return &it->second;
    if (bad.count(va)) return nullptr;
    if (is_code(va)) {
        Insn n{};
        n.va = va;
        ZydisDecodedOperand all[ZYDIS_MAX_OPERAND_COUNT];
        const size_t left = xbe.image.size() - (va - xbe.base);
        if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, &xbe.image[va - xbe.base], left, &n.i, all))) {
            std::copy(all, all + n.i.operand_count_visible, n.op);
            return &insns.emplace(va, n).first->second;
        }
    }
    bad.insert(va);
    return nullptr;
}

static bool cond_jump(const Insn& n) { return n.i.meta.category == ZYDIS_CATEGORY_COND_BR; }
static bool ends_flow(const Insn& n) {
    switch (n.i.mnemonic) {
    case ZYDIS_MNEMONIC_JMP: case ZYDIS_MNEMONIC_RET: case ZYDIS_MNEMONIC_IRETD: case ZYDIS_MNEMONIC_HLT:
    case ZYDIS_MNEMONIC_INT3: case ZYDIS_MNEMONIC_UD2: return true;
    default: return false;
    }
}
static bool has_target(const Insn& n) {
    return n.i.operand_count_visible >= 1 && n.op[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && n.op[0].imm.is_relative;
}
static uint32_t target_of(const Insn& n) { return n.next() + uint32_t(n.op[0].imm.value.s); }
// jmp dword ptr [reg*4 + table]
static bool is_table_jump(const Insn& n) {
    return n.i.mnemonic == ZYDIS_MNEMONIC_JMP && n.op[0].type == ZYDIS_OPERAND_TYPE_MEMORY && n.op[0].mem.scale == 4 &&
           n.op[0].mem.index != ZYDIS_REGISTER_NONE && n.op[0].mem.base == ZYDIS_REGISTER_NONE && n.op[0].mem.disp.value;
}

// Instructions no compiled Xbox function starts with or contains; a speculative walk that meets one is in data.
static bool implausible(const Insn& n) {
    switch (n.i.mnemonic) {
    case ZYDIS_MNEMONIC_IN: case ZYDIS_MNEMONIC_OUT: case ZYDIS_MNEMONIC_INSB: case ZYDIS_MNEMONIC_INSD: case ZYDIS_MNEMONIC_OUTSB:
    case ZYDIS_MNEMONIC_OUTSD: case ZYDIS_MNEMONIC_ARPL: case ZYDIS_MNEMONIC_BOUND: case ZYDIS_MNEMONIC_INTO: case ZYDIS_MNEMONIC_AAA:
    case ZYDIS_MNEMONIC_AAS: case ZYDIS_MNEMONIC_DAA: case ZYDIS_MNEMONIC_DAS: case ZYDIS_MNEMONIC_AAM: case ZYDIS_MNEMONIC_AAD:
    case ZYDIS_MNEMONIC_LES: case ZYDIS_MNEMONIC_LDS: case ZYDIS_MNEMONIC_HLT: case ZYDIS_MNEMONIC_IRETD: case ZYDIS_MNEMONIC_IRET:
    case ZYDIS_MNEMONIC_SALC: case ZYDIS_MNEMONIC_INT1: case ZYDIS_MNEMONIC_SYSCALL: case ZYDIS_MNEMONIC_SYSRET: case ZYDIS_MNEMONIC_BNDLDX:
    case ZYDIS_MNEMONIC_BNDSTX: return true;
    default: break;
    }
    if (n.i.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) return true;
    // add [eax], al: a run of zeros
    return n.i.length == 2 && n.i.opcode == 0 && n.i.opcode_map == ZYDIS_OPCODE_MAP_DEFAULT && n.op[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
           n.op[0].mem.base == ZYDIS_REGISTER_EAX;
}

void Analysis::read_table(const Insn& jmp, uint32_t) {
    if (tables.count(jmp.va)) return;
    const uint32_t t = uint32_t(jmp.op[0].mem.disp.value);
    std::vector<uint32_t> out;
    auto valid = [&](uint32_t at) {
        if (!xbe.in_image(at, 4) || covered[at - xbe.base] == 1) return false;
        const uint32_t v = xbe.u32(at);
        return is_code(v) && v - jmp.va + 0x10000 < 0x20000 && insn(v);
    };
    auto take = [&](uint32_t at) {
        out.push_back(xbe.u32(at));
        for (int k = 0; k < 4; k++) covered[at - xbe.base + k] = 2;
    };
    // Entry 0 may be missing where the index is known not to be 0.
    for (uint32_t a = valid(t) ? t : t + 4; valid(a) && out.size() < 1024; a += 4) take(a);
    // memcpy and friends index backwards from the end of a table.
    for (uint32_t a = t - 4; valid(a) && out.size() < 1024; a -= 4) take(a);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    if (out.empty()) {
        char b[96];
        std::snprintf(b, sizeof b, "%08X: jump table at %08X can't be read", jmp.va, t);
        warnings.push_back(b);
    }
    tables[jmp.va] = std::move(out);
}

// Whether a function could start here: where compilers align them, or right after code that does not fall through.
bool Analysis::plausible_start(uint32_t v) const {
    if (!(v & 15)) return true;
    if (!xbe.in_image(v - 5, 5)) return false;
    const uint8_t b = xbe.u8(v - 1);
    return b == 0x90 || b == 0xCC || b == 0xC3 || (xbe.u8(v - 3) == 0xC2 && !b) || xbe.u8(v - 5) == 0xE9 || xbe.u8(v - 2) == 0xEB;
}

void Analysis::add_entry(uint32_t va) {
    if (is_code(va) && entries.insert(va).second) work_.push_back(va);
}

// Walks everything reachable from `entry` without leaving through calls. A speculative walk changes nothing and
// fails when it looks like data.
bool Analysis::explore(uint32_t entry, bool speculative, std::vector<uint32_t>* found) {
    std::vector<uint32_t> todo{entry};
    std::unordered_set<uint32_t> seen;
    auto ref = [&](uint32_t v) {  // the address of a function, taken by code
        if (is_code(v) && covered[v - xbe.base] == 0 && plausible_start(v) && insn(v)) found->push_back(v);
    };
    while (!todo.empty()) {
        uint32_t va = todo.back();
        todo.pop_back();
        while (seen.insert(va).second) {
            const Insn* n = insn(va);
            if (!n || (speculative && implausible(*n))) {
                if (speculative) return false;
                char b[96];
                std::snprintf(b, sizeof b, "%08X: runs into bytes that are not code at %08X", entry, va);
                warnings.push_back(b);
                break;
            }
            if (speculative && covered[va - xbe.base] == 2) return false;
            if (speculative && n->i.length == 1 && n->i.opcode != 0x90 && xbe.in_image(va, 4) && xbe.u32(va) == n->i.opcode * 0x01010101u) return false;
            if (!speculative)
                for (int k = 0; k < n->i.length; k++) covered[va - xbe.base + k] = 1;
            const bool call = n->i.meta.category == ZYDIS_CATEGORY_CALL;
            if (has_target(*n)) {
                const uint32_t t = target_of(*n);
                if (!is_code(t)) {
                    if (speculative) return false;
                    if (const XbeSection* x = xbe.section_at(t); x && std::find(cfg.sections.begin(), cfg.sections.end(), x->name) == cfg.sections.end()) missing_sections[x->name]++;
                } else if (call) {
                    if (!speculative) found->push_back(t);
                } else if (!entries.count(t) || t == entry) {
                    todo.push_back(t);
                }
            } else if (is_table_jump(*n)) {
                if (!speculative) {
                    read_table(*n, entry);
                    for (uint32_t t : tables[va]) todo.push_back(t);
                }
            } else if (!speculative) {
                for (int k = 0; k < n->i.operand_count_visible; k++)
                    if (n->op[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && n->i.operand_width == 32) ref(uint32_t(n->op[k].imm.value.u));
            }
            if (ends_flow(*n)) break;
            va = n->next();
        }
    }
    return true;
}

void Analysis::drain() {
    while (!work_.empty()) {
        const uint32_t e = work_.back();
        work_.pop_back();
        std::vector<uint32_t> found;
        explore(e, false, &found);
        for (uint32_t f : found) add_entry(f);
    }
}

// Tables of function pointers in data: virtual tables, callbacks, initialisers.
void Analysis::scan_data() {
    for (auto& s : xbe.sections) {
        for (uint32_t a = (s.va + 3) & ~3u; a + 4 <= s.va + s.raw_size && a + 4 <= s.va + s.vsize; a += 4) {
            // Compilers keep jump tables beside the code. One in data holds functions, even where a jump goes through it:
            // other code may call the same table, so each of them has to exist by itself.
            if (is_code(a)) continue;
            const uint32_t v = xbe.u32(a);
            if (!is_code(v) || entries.count(v)) continue;
            const uint8_t c = covered[v - xbe.base];
            if (c == 2 || !plausible_start(v)) continue;
            if (c == 1) {
                // Inside known code: a function only if it starts where the compiler puts functions.
                const uint8_t before = xbe.u8(v - 1);
                if ((v & 15) || !(before == 0x90 || before == 0xCC || before == 0xC3) || !insns.count(v)) continue;
                add_entry(v);
                continue;
            }
            std::vector<uint32_t> none;
            if (explore(v, true, &none)) add_entry(v);
        }
    }
    drain();
}

static uint32_t padding(const Xbe& x, uint32_t a, uint32_t end) {
    static const uint8_t pads[][8] = {{1, 0x90}, {1, 0xCC}, {2, 0x8B, 0xFF}, {2, 0x8B, 0xC0}, {3, 0x8D, 0x49, 0x00}, {3, 0x8D, 0x40, 0x00},
        {4, 0x8D, 0x64, 0x24, 0x00}, {6, 0x8D, 0x9B, 0, 0, 0, 0}, {7, 0x8D, 0xA4, 0x24, 0, 0, 0, 0}, {6, 0x8D, 0x80, 0, 0, 0, 0}};
    for (auto& p : pads) {
        if (a + p[0] > end) continue;
        bool same = true;
        for (int i = 0; i < p[0]; i++) same &= x.u8(a + i) == p[1 + i];
        if (same) return p[0];
    }
    return 0;
}

// What nothing refers to: code reached only through pointers this analysis can't follow.
void Analysis::scan_gaps() {
    for (auto& s : xbe.sections) {
        if (!is_code(s.va)) continue;
        const uint32_t end = s.va + std::min(s.raw_size, s.vsize);
        for (uint32_t a = s.va; a < end;) {
            if (covered[a - xbe.base] || !is_code(a)) { a++; continue; }
            if (uint32_t p = padding(xbe, a, end)) { a += p; continue; }
            std::vector<uint32_t> none;
            if (insn(a) && explore(a, true, &none)) {
                add_entry(a);
                drain();
                if (covered[a - xbe.base]) continue;
            }
            a = (a + 16) & ~15u;
        }
    }
}

void Analysis::build(uint32_t entry) {
    Function& f = functions[entry];
    f.entry = entry;
    std::vector<uint32_t> todo{entry};
    std::set<uint32_t> leaders{entry};
    std::map<uint32_t, const Insn*> body;
    auto jump = [&](uint32_t t) {
        if (is_tail(f, t) || !is_code(t)) return;
        leaders.insert(t);
        todo.push_back(t);
    };
    while (!todo.empty()) {
        uint32_t va = todo.back();
        todo.pop_back();
        while (!body.count(va)) {
            const Insn* n = insn(va);
            if (!n) break;
            body[va] = n;
            if (n->i.meta.category != ZYDIS_CATEGORY_CALL && has_target(*n)) jump(target_of(*n));
            else if (is_table_jump(*n)) {
                read_table(*n, entry);
                for (uint32_t t : tables[va]) jump(t);
            }
            if (ends_flow(*n)) break;
            if (cond_jump(*n)) leaders.insert(n->next());
            va = n->next();
        }
    }
    for (uint32_t l : leaders) {
        if (!body.count(l)) continue;
        Block b;
        b.start = l;
        uint32_t va = l;
        for (;;) {
            auto it = body.find(va);
            if (it == body.end()) break;
            const Insn* n = it->second;
            b.insns.push_back(n);
            va = n->next();
            if (n->i.meta.category != ZYDIS_CATEGORY_CALL && has_target(*n)) {
                const uint32_t t = target_of(*n);
                if (!is_tail(f, t) && body.count(t)) b.succ.push_back(t);
            } else if (is_table_jump(*n)) {
                for (uint32_t t : tables[n->va])
                    if (!is_tail(f, t) && body.count(t)) b.succ.push_back(t);
            }
            if (ends_flow(*n)) break;
            if (leaders.count(va)) { b.succ.push_back(va); break; }
        }
        b.end = va;
        f.blocks[l] = std::move(b);
    }
}

void Analysis::run() {
    add_entry(xbe.entry);
    for (uint32_t s : cfg.seeds) add_entry(s);
    for (uint32_t s : cfg.hooks) add_entry(s);
    drain();
    for (size_t before = 0; before != entries.size();) {
        before = entries.size();
        scan_data();
        scan_gaps();
    }
    for (uint32_t e : entries)
        if (insn(e)) build(e);
}

}  // namespace duke
