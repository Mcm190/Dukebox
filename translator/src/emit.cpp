// The code generator. One guest function becomes one C function; one basic block becomes one labelled scope.
//
// Three things are kept symbolic inside a block, so that the C compiler sees plain arithmetic:
//   flags   the last operation that set each flag; conditions are written from its operands
//   x87     the register stack, as C doubles, written back where the block ends or something is called
//   FPSW    the outcome of the last comparison
#include "emit.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>

namespace duke {
namespace {

std::string fmt(const char* f, ...) {
    char b[1024];
    va_list v;
    va_start(v, f);
    const int n = std::vsnprintf(b, sizeof b, f, v);
    va_end(v);
    if (n < int(sizeof b)) return b;
    std::string s(size_t(n) + 1, 0);
    va_start(v, f);
    std::vsnprintf(s.data(), s.size(), f, v);
    va_end(v);
    s.resize(size_t(n));
    return s;
}

enum Flag { CF, ZF, SF, OF, PF, FLAGS };
const char* const kFlagVar[FLAGS] = {"cf", "zf", "sf", "of", "pf"};
const char* const kReg[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};

uint32_t flag_mask(ZydisAccessedFlagsMask f) {
    uint32_t m = 0;
    if (f & ZYDIS_CPUFLAG_CF) m |= 1 << CF;
    if (f & ZYDIS_CPUFLAG_ZF) m |= 1 << ZF;
    if (f & ZYDIS_CPUFLAG_SF) m |= 1 << SF;
    if (f & ZYDIS_CPUFLAG_OF) m |= 1 << OF;
    if (f & ZYDIS_CPUFLAG_PF) m |= 1 << PF;
    return m;
}

struct Rec {  // how to compute flags from an earlier operation
    enum Kind { Exprs, Sub, Logic } kind = Exprs;
    int bits = 32;
    std::string a, b, r;
    std::string e[FLAGS];
};
using RecP = std::shared_ptr<Rec>;

struct Slot { std::string name; bool dirty = false; };

class Emitter {
public:
    Emitter(Analysis& a, const Function& f) : an_(a), f_(f), io_(a.is_mmio(f.entry)) {}
    std::string run();
    size_t traps = 0;

private:
    Analysis& an_;
    const Function& f_;
    const bool io_;
    std::string o_;
    uint32_t used_ = 1u << 4, xused_ = 0;  // registers the function touches
    std::map<uint32_t, uint32_t> live_out_;
    int n_ = 0;
    const Insn* in_ = nullptr;
    // flags
    RecP src_[FLAGS];
    uint32_t live_after_ = 0;
    // x87
    std::map<int, Slot> fp_;
    int cur_ = 0, tn_ = 0;
    bool t_ = false;
    std::string fsw_;

    void line(const std::string& s) { o_ += "    "; o_ += s; o_ += '\n'; }
    int id() { return ++n_; }

    // ---- operands ----
    static const char* U(int b) { return b == 8 ? "u8" : b == 16 ? "u16" : b == 64 ? "u64" : "u32"; }
    static const char* S(int b) { return b == 8 ? "s8" : b == 16 ? "s16" : b == 64 ? "s64" : "s32"; }
    static int gpr(ZydisRegister r, int* shift) {
        *shift = 0;
        if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI) return r - ZYDIS_REGISTER_EAX;
        if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI) return r - ZYDIS_REGISTER_AX;
        if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_BL) return r - ZYDIS_REGISTER_AL;
        if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH) { *shift = 8; return r - ZYDIS_REGISTER_AH; }
        return -1;
    }
    std::string reg(ZydisRegister r, int bits) {
        int sh;
        const int g = gpr(r, &sh);
        if (g < 0) return "";
        used_ |= 1u << g;
        if (bits == 32) return kReg[g];
        return sh ? fmt("(u8)(%s>>8)", kReg[g]) : fmt("(%s)%s", U(bits), kReg[g]);
    }
    std::string address(const ZydisDecodedOperand& op, bool segment = true) {
        std::string s;
        auto& m = op.mem;
        auto add = [&](const std::string& t) { s += s.empty() ? t : "+" + t; };
        if (segment && m.segment == ZYDIS_REGISTER_FS) add("c->fs");
        if (m.base != ZYDIS_REGISTER_NONE) add(reg(m.base, 32));
        if (m.index != ZYDIS_REGISTER_NONE) add(m.scale > 1 ? fmt("%s*%u", reg(m.index, 32).c_str(), m.scale) : reg(m.index, 32));
        const uint32_t d = uint32_t(m.disp.value);
        if (d || s.empty()) add(fmt("0x%Xu", d));
        return s;
    }
    bool io(const ZydisDecodedOperand& op) const {
        return io_ && op.mem.base != ZYDIS_REGISTER_ESP && op.mem.segment != ZYDIS_REGISTER_FS &&
               !(op.mem.base == ZYDIS_REGISTER_NONE && op.mem.index == ZYDIS_REGISTER_NONE && uint32_t(op.mem.disp.value) < 0xFD000000u);
    }
    std::string load(const ZydisDecodedOperand& op, int bits) {
        return io(op) && bits <= 32 ? fmt("io_ld%d(c,%s)", bits, address(op).c_str()) : fmt("ld%d(M,%s)", bits, address(op).c_str());
    }
    std::string rd(const ZydisDecodedOperand& op, int bits) {
        switch (op.type) {
        case ZYDIS_OPERAND_TYPE_REGISTER: return reg(op.reg.value, bits);
        case ZYDIS_OPERAND_TYPE_MEMORY: return load(op, bits);
        case ZYDIS_OPERAND_TYPE_IMMEDIATE: {
            const uint32_t v = uint32_t(op.imm.value.u);
            return fmt("0x%Xu", bits == 8 ? v & 0xFF : bits == 16 ? v & 0xFFFF : v);
        }
        default: return "";
        }
    }
    void wreg(ZydisRegister r, int bits, const std::string& v) {
        int sh;
        const int g = gpr(r, &sh);
        used_ |= 1u << g;
        if (bits == 32) line(fmt("%s=%s;", kReg[g], v.c_str()));
        else if (sh) line(fmt("%s=(%s&0xFFFF00FFu)|(u32)(u8)(%s)<<8;", kReg[g], kReg[g], v.c_str()));
        else line(fmt("%s=(%s&0x%Xu)|(u32)(%s)(%s);", kReg[g], kReg[g], bits == 8 ? 0xFFFFFF00u : 0xFFFF0000u, U(bits), v.c_str()));
    }
    void store(const ZydisDecodedOperand& op, int bits, const std::string& v) {
        if (io(op) && bits <= 32) line(fmt("io_sd%d(c,%s,%s);", bits, address(op).c_str(), v.c_str()));
        else line(fmt("sd%d(M,%s,%s);", bits, address(op).c_str(), v.c_str()));
    }
    void wr(const ZydisDecodedOperand& op, int bits, const std::string& v) {
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) wreg(op.reg.value, bits, v);
        else store(op, bits, v);
    }
    std::string xr(const ZydisDecodedOperand& op) {
        const int i = op.reg.value - ZYDIS_REGISTER_XMM0;
        xused_ |= 1u << i;
        return fmt("x%d", i);
    }
    static bool is_xmm(const ZydisDecodedOperand& op) {
        return op.type == ZYDIS_OPERAND_TYPE_REGISTER && op.reg.value >= ZYDIS_REGISTER_XMM0 && op.reg.value <= ZYDIS_REGISTER_XMM7;
    }
    static bool is_mm(const ZydisDecodedOperand& op) {
        return op.type == ZYDIS_OPERAND_TYPE_REGISTER && op.reg.value >= ZYDIS_REGISTER_MM0 && op.reg.value <= ZYDIS_REGISTER_MM7;
    }
    static bool is_mem(const ZydisDecodedOperand& op) { return op.type == ZYDIS_OPERAND_TYPE_MEMORY; }
    static int bits(const ZydisDecodedOperand& op) { return op.size; }

    // ---- flags ----
    void set(uint32_t mask, const RecP& r) {
        for (int i = 0; i < FLAGS; i++)
            if (mask >> i & 1) src_[i] = r;
    }
    std::string flag(int f) {
        const RecP& r = src_[f];
        if (!r) return kFlagVar[f];
        if (!r->e[f].empty()) return r->e[f];
        const char* s = S(r->bits);
        switch (f) {
        case ZF: return fmt("(%s==0)", r->r.c_str());
        case SF: return fmt("((%s)%s<0)", s, r->r.c_str());
        case PF: return fmt("parity(%s)", r->r.c_str());
        case CF: return r->kind == Rec::Sub ? fmt("(%s<%s)", r->a.c_str(), r->b.c_str()) : "0u";
        default: return r->kind == Rec::Sub ? fmt("(((%s^%s)&(%s^%s))>>%d&1)", r->a.c_str(), r->b.c_str(), r->a.c_str(), r->r.c_str(), r->bits - 1) : "0u";
        }
    }
    // Copies the flags in `mask` that are still symbolic into their variables.
    void settle(uint32_t mask) {
        std::string s;
        for (int i = 0; i < FLAGS; i++)
            if ((mask >> i & 1) && src_[i]) s += fmt("%s=%s;", kFlagVar[i], flag(i).c_str());
        if (!s.empty()) line(s);
        for (int i = 0; i < FLAGS; i++)
            if (mask >> i & 1) src_[i] = nullptr;
    }
    std::string cond(int cc) {  // cc: low 4 bits of the opcode
        const bool neg = cc & 1;
        auto same = [&](std::initializer_list<int> fs) -> const Rec* {
            const Rec* r = src_[*fs.begin()].get();
            for (int f : fs)
                if (src_[f].get() != r) return nullptr;
            return r && r->kind != Rec::Exprs ? r : nullptr;
        };
        auto cmp = [&](const Rec* r, bool sgn, const char* op) {
            const std::string b = r->kind == Rec::Logic ? "0" : r->b, a = r->kind == Rec::Logic ? r->r : r->a;
            return sgn ? fmt("((%s)%s%s(%s)%s)", S(r->bits), a.c_str(), op, S(r->bits), b.c_str()) : fmt("(%s%s%s)", a.c_str(), op, b.c_str());
        };
        const Rec* r;
        switch (cc >> 1) {
        case 0: return neg ? fmt("!%s", flag(OF).c_str()) : flag(OF);
        case 1: return neg ? fmt("!%s", flag(CF).c_str()) : flag(CF);
        case 2:
            if ((r = same({ZF}))) return cmp(r, false, neg ? "!=" : "==");
            return neg ? fmt("!%s", flag(ZF).c_str()) : flag(ZF);
        case 3:
            if ((r = same({CF, ZF}))) return cmp(r, false, neg ? ">" : "<=");
            return neg ? fmt("!(%s|%s)", flag(CF).c_str(), flag(ZF).c_str()) : fmt("(%s|%s)", flag(CF).c_str(), flag(ZF).c_str());
        case 4: return neg ? fmt("!%s", flag(SF).c_str()) : flag(SF);
        case 5: return neg ? fmt("!%s", flag(PF).c_str()) : flag(PF);
        case 6:
            if ((r = same({SF, OF}))) return cmp(r, true, neg ? ">=" : "<");
            return fmt("(%s%s%s)", flag(SF).c_str(), neg ? "==" : "!=", flag(OF).c_str());
        default:
            if ((r = same({SF, OF, ZF}))) return cmp(r, true, neg ? ">" : "<=");
            return neg ? fmt("(!%s&&%s==%s)", flag(ZF).c_str(), flag(SF).c_str(), flag(OF).c_str())
                       : fmt("(%s||%s!=%s)", flag(ZF).c_str(), flag(SF).c_str(), flag(OF).c_str());
        }
    }
    static uint32_t reads(const Insn& n) { return n.i.cpu_flags ? flag_mask(n.i.cpu_flags->tested) : 0; }
    static uint32_t writes(const Insn& n) {
        if (n.i.meta.category == ZYDIS_CATEGORY_CALL) return (1 << FLAGS) - 1;
        if (!n.i.cpu_flags) return 0;
        return flag_mask(n.i.cpu_flags->modified | n.i.cpu_flags->set_0 | n.i.cpu_flags->set_1 | n.i.cpu_flags->undefined);
    }
    static bool shift_by_cl(const Insn& n) {
        switch (n.i.mnemonic) {
        case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR:
        case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR: return n.op[1].type == ZYDIS_OPERAND_TYPE_REGISTER;
        case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: return n.op[2].type == ZYDIS_OPERAND_TYPE_REGISTER;
        default: return false;
        }
    }
    static bool repeats(const Insn& n) { return n.i.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE); }
    static uint32_t kills(const Insn& n) { return shift_by_cl(n) || (repeats(n) && n.i.mnemonic != ZYDIS_MNEMONIC_RET) ? 0 : writes(n); }
    void liveness();

    // ---- x87 ----
    std::string stx(int rel) {
        if (!t_) { line(fmt("const u32 T%d=c->fptop;", ++tn_)); t_ = true; }
        return fmt("c->st[(T%d+%d)&7]", tn_, rel & 7);
    }
    std::string fget(int i) {
        const int r = cur_ + i;
        auto it = fp_.find(r);
        if (it != fp_.end()) return it->second.name;
        const std::string at = stx(r), nm = fmt("d%d", id());
        line(fmt("double %s=%s;", nm.c_str(), at.c_str()));
        fp_[r] = {nm, false};
        return nm;
    }
    void fset(int i, const std::string& e) {
        const std::string nm = fmt("d%d", id());
        line(fmt("double %s=%s;", nm.c_str(), e.c_str()));
        fp_[cur_ + i] = {nm, true};
    }
    void fpush(const std::string& e) { cur_--; fset(0, e); }
    void fpop() { fp_.erase(cur_); cur_++; }
    void fswap(int i) {
        fget(0);
        fget(i);
        std::swap(fp_[cur_].name, fp_[cur_ + i].name);
        fp_[cur_].dirty = fp_[cur_ + i].dirty = true;
    }
    void fflush_(bool forget = true) {
        std::string s;
        for (auto& [r, v] : fp_)
            if (v.dirty && r >= cur_) { s += stx(r) + "=" + v.name + ";"; v.dirty = false; }
        if (cur_) { stx(0); s += fmt("c->fptop=(T%d+%d)&7;", tn_, cur_ & 7); }
        if (!s.empty()) line(s);
        if (forget) { fp_.clear(); cur_ = 0; t_ = false; }
        fsw_.clear();
    }
    void fcom(const std::string& a, const std::string& b) {
        const int k = id();
        line(fmt("u32 w%d=fcmp(%s,%s);c->fpsw=w%d;", k, a.c_str(), b.c_str(), k));
        fsw_ = fmt("w%d", k);
    }
    bool fpu();
    bool sse();
    bool mmx();

    // ---- control flow ----
    void block(const Block& b);
    void call(uint32_t target);
    void leave_to(uint32_t target);  // tail call
    void jump(const std::string& cond, uint32_t target);
    bool insn();
    void trap(const char* what) {
        traps++;
        line(fmt("SAVE;duke_host->trap(c,0x%Xu,\"%s\");LOAD;", in_->va, what));
    }
    void alu(int op);
    void shift();
    void string_op();
};

void Emitter::liveness() {
    std::map<uint32_t, uint32_t> in;
    for (bool again = true; again;) {
        again = false;
        for (auto it = f_.blocks.rbegin(); it != f_.blocks.rend(); ++it) {
            uint32_t l = 0;
            for (uint32_t s : it->second.succ) l |= in[s];
            live_out_[it->first] = l;
            for (auto n = it->second.insns.rbegin(); n != it->second.insns.rend(); ++n) l = (l & ~kills(**n)) | reads(**n);
            if (l != in[it->first]) { in[it->first] = l; again = true; }
        }
    }
}

void Emitter::call(uint32_t t) {
    if (an_.functions.count(t) && std::find(an_.cfg.hooks.begin(), an_.cfg.hooks.end(), t) == an_.cfg.hooks.end()) line(fmt("SAVE;f_%08X(c);LOAD;", t));
    else line(fmt("SAVE;DUKE_CALLT(0x%Xu);LOAD;", t));
}
void Emitter::leave_to(uint32_t t) {
    if (an_.functions.count(t) && std::find(an_.cfg.hooks.begin(), an_.cfg.hooks.end(), t) == an_.cfg.hooks.end()) line(fmt("SAVE;TAIL f_%08X(c);", t));
    else line(fmt("SAVE;duke_host->call(c,0x%Xu);return;", t));
}
void Emitter::jump(const std::string& cond, uint32_t t) {
    const std::string pre = cond.empty() ? "" : "if(" + cond + ")";
    if (an_.is_tail(f_, t) || !f_.blocks.count(t)) {
        if (!cond.empty()) line(pre + "{");
        leave_to(t);
        if (!cond.empty()) line("}");
    } else if (t <= in_->va) {
        line(pre + fmt("{POLL;goto L_%X;}", t));
    } else {
        line(pre + fmt("goto L_%X;", t));
    }
}

void Emitter::alu(int kind) {  // the eight classic operations, in opcode order; 8: neg, 9: inc, 10: dec, 11: test
    const Insn& n = *in_;
    const int b = bits(n.op[0]), k = id();
    const char* u = U(b);
    const std::string A = fmt("a%d", k), B = fmt("b%d", k), R = fmt("r%d", k);
    const uint32_t all = (1 << FLAGS) - 1;
    auto r = std::make_shared<Rec>();
    r->bits = b;
    r->a = A; r->b = B; r->r = R;
    // xor r,r and sub r,r: no dependence on the old value
    if ((kind == 6 || kind == 5) && n.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER && n.op[1].type == ZYDIS_OPERAND_TYPE_REGISTER && n.op[0].reg.value == n.op[1].reg.value) {
        line(fmt("%s %s=0;", u, R.c_str()));
        wr(n.op[0], b, R);
        r->kind = Rec::Logic;
        return set(all, r);
    }
    std::string sb = kind == 8 || kind == 9 || kind == 10 ? "1u" : rd(n.op[1], b);
    if (kind != 7 && kind != 11 && kind < 8 && (kind == 2 || kind == 3)) {}
    line(fmt("%s %s=%s,%s=%s;", u, A.c_str(), rd(n.op[0], b).c_str(), B.c_str(), sb.c_str()));
    const char *a = A.c_str(), *bb = B.c_str(), *rr = R.c_str();
    std::string add_of = fmt("((~(%s^%s)&(%s^%s))>>%d&1)", a, bb, a, rr, b - 1);
    switch (kind) {
    case 0: line(fmt("%s %s=(%s)(%s+%s);", u, rr, u, a, bb)); r->e[CF] = fmt("(%s<%s)", rr, a); r->e[OF] = add_of; break;
    case 1: case 4: case 6: line(fmt("%s %s=(%s)(%s%s%s);", u, rr, u, a, kind == 1 ? "|" : kind == 4 ? "&" : "^", bb)); r->kind = Rec::Logic; break;
    case 11: line(fmt("%s %s=(%s)(%s&%s);", u, rr, u, a, bb)); r->kind = Rec::Logic; break;
    case 2:
        line(fmt("u64 q%d=(u64)%s+%s+%s;%s %s=(%s)q%d;", k, a, bb, flag(CF).c_str(), u, rr, u, k));
        r->e[CF] = fmt("((u32)(q%d>>%d)&1)", k, b); r->e[OF] = add_of;
        break;
    case 3:
        line(fmt("u64 q%d=(u64)%s-%s-%s;%s %s=(%s)q%d;", k, a, bb, flag(CF).c_str(), u, rr, u, k));
        r->e[CF] = fmt("((u32)(q%d>>%d)&1)", k, b);
        r->e[OF] = fmt("(((%s^%s)&(%s^%s))>>%d&1)", a, bb, a, rr, b - 1);
        break;
    case 5: case 7: line(fmt("%s %s=(%s)(%s-%s);", u, rr, u, a, bb)); r->kind = Rec::Sub; break;
    case 8:
        line(fmt("%s %s=(%s)(0u-%s);", u, rr, u, a));
        r->e[CF] = fmt("(%s!=0)", a); r->e[OF] = fmt("(%s==(%s)0x%Xu)", a, u, 1u << (b - 1));
        break;
    case 9: line(fmt("%s %s=(%s)(%s+1u);", u, rr, u, a)); r->e[OF] = fmt("(%s==(%s)0x%Xu)", rr, u, 1u << (b - 1)); break;
    case 10: line(fmt("%s %s=(%s)(%s-1u);", u, rr, u, a)); r->e[OF] = fmt("(%s==(%s)0x%Xu)", a, u, 1u << (b - 1)); break;
    }
    if (kind != 7 && kind != 11) wr(n.op[0], b, R);
    set(kind == 9 || kind == 10 ? all & ~(1u << CF) : all, r);
}

void Emitter::shift() {
    const Insn& n = *in_;
    const int b = bits(n.op[0]), k = id();
    const char* u = U(b);
    const auto m = n.i.mnemonic;
    const bool dbl = m == ZYDIS_MNEMONIC_SHLD || m == ZYDIS_MNEMONIC_SHRD;
    const ZydisDecodedOperand& cnt = n.op[dbl ? 2 : 1];
    const bool var = cnt.type == ZYDIS_OPERAND_TYPE_REGISTER;
    const std::string N = var ? fmt("n%d", k) : fmt("%u", uint32_t(cnt.imm.value.u) & 31);
    if (!var && (uint32_t(cnt.imm.value.u) & 31) == 0) return;
    const uint32_t touched = writes(n) & live_after_;
    const std::string cf_in = m == ZYDIS_MNEMONIC_RCL || m == ZYDIS_MNEMONIC_RCR ? flag(CF) : "";
    if (var) line(fmt("u32 n%d=ecx&31;", k)), used_ |= 2;
    const std::string A = fmt("a%d", k), R = fmt("r%d", k), C = fmt("k%d", k);
    line(fmt("%s %s=%s;", u, A.c_str(), rd(n.op[0], b).c_str()));
    const char *a = A.c_str(), *r = R.c_str(), *c = C.c_str(), *nn = N.c_str();
    auto rec = std::make_shared<Rec>();
    rec->bits = b;
    rec->a = A; rec->r = R; rec->e[CF] = C;
    bool zsp = true;
    switch (m) {
    case ZYDIS_MNEMONIC_SHL:
        line(fmt("u64 q%d=(u64)%s<<%s;%s %s=(%s)q%d;u32 %s=(u32)(q%d>>%d)&1;", k, a, nn, u, r, u, k, c, k, b));
        rec->e[OF] = fmt("(((%s)%s<0)^%s)", S(b), r, c);
        break;
    case ZYDIS_MNEMONIC_SHR:
        line(fmt("%s %s=(%s)((u32)%s>>%s);u32 %s=(u32)(((u64)%s<<1)>>%s)&1;", u, r, u, a, nn, c, a, nn));
        rec->e[OF] = fmt("((%s)%s<0)", S(b), a);
        break;
    case ZYDIS_MNEMONIC_SAR:
        line(fmt("%s %s=(%s)((s32)(%s)%s>>%s);u32 %s=(u32)(((s64)(%s)%s*2)>>%s)&1;", u, r, u, S(b), a, nn, c, S(b), a, nn));
        rec->e[OF] = "0u";
        break;
    case ZYDIS_MNEMONIC_ROL:
        line(fmt("u32 g%d=%s&%d;%s %s=(%s)(((u32)%s<<g%d)|((u32)%s>>((%d-g%d)&%d)));u32 %s=%s&1;", k, nn, b - 1, u, r, u, a, k, a, b, k, b - 1, c, r));
        rec->e[OF] = fmt("(((%s)%s<0)^%s)", S(b), r, c); zsp = false;
        break;
    case ZYDIS_MNEMONIC_ROR:
        line(fmt("u32 g%d=%s&%d;%s %s=(%s)(((u32)%s>>g%d)|((u32)%s<<((%d-g%d)&%d)));u32 %s=((%s)%s<0);", k, nn, b - 1, u, r, u, a, k, a, b, k, b - 1, c, S(b), r));
        rec->e[OF] = "0u"; zsp = false;
        break;
    case ZYDIS_MNEMONIC_RCL:
        line(fmt("%s %s=%s;u32 %s=%s;for(u32 i=%s;i;i--){u32 t=%s>>%d&1;%s=(%s)(%s<<1|%s);%s=t;}", u, r, a, c, cf_in.c_str(), nn, r, b - 1, r, u, r, c, c));
        rec->e[OF] = "0u"; zsp = false;
        break;
    case ZYDIS_MNEMONIC_RCR:
        line(fmt("%s %s=%s;u32 %s=%s;for(u32 i=%s;i;i--){u32 t=%s&1;%s=(%s)(%s>>1|%s<<%d);%s=t;}", u, r, a, c, cf_in.c_str(), nn, r, r, u, r, c, b - 1, c));
        rec->e[OF] = "0u"; zsp = false;
        break;
    case ZYDIS_MNEMONIC_SHLD:
        line(fmt("u64 q%d=((u64)%s<<%d|%s)<<%s;%s %s=(%s)(q%d>>%d);u32 %s=%s?(u32)((u64)%s>>(%d-%s))&1:0;", k, a, b, rd(n.op[1], b).c_str(), nn, u, r, u, k, b, c, nn, a, b, nn));
        rec->e[OF] = "0u";
        break;
    default:  // SHRD
        line(fmt("u64 q%d=((u64)%s<<%d|%s);%s %s=(%s)(q%d>>%s);u32 %s=(u32)((q%d<<1)>>%s)&1;", k, rd(n.op[1], b).c_str(), b, a, u, r, u, k, nn, c, k, nn));
        rec->e[OF] = "0u";
        break;
    }
    const uint32_t mask = zsp ? (1u << FLAGS) - 1 : (1u << CF | 1u << OF);
    if (var && touched) {  // a count of zero leaves the flags alone
        settle(touched);
        RecP old[FLAGS];
        set(mask, rec);
        std::string s = fmt("if(%s){", nn);
        for (int i = 0; i < FLAGS; i++)
            if ((touched & mask) >> i & 1) s += fmt("%s=%s;", kFlagVar[i], flag(i).c_str());
        line(s + "}");
        set(mask, nullptr);
    } else if (!var) {
        set(mask, rec);
    }
    wr(n.op[0], b, R);
}

void Emitter::string_op() {
    const Insn& n = *in_;
    int size = 4;
    enum { Movs, Stos, Lods, Scas, Cmps } what = Movs;
    switch (n.i.mnemonic) {
    case ZYDIS_MNEMONIC_MOVSB: size = 1; break;
    case ZYDIS_MNEMONIC_MOVSW: size = 2; break;
    case ZYDIS_MNEMONIC_MOVSD: break;
    case ZYDIS_MNEMONIC_STOSB: size = 1; what = Stos; break;
    case ZYDIS_MNEMONIC_STOSW: size = 2; what = Stos; break;
    case ZYDIS_MNEMONIC_STOSD: what = Stos; break;
    case ZYDIS_MNEMONIC_LODSB: size = 1; what = Lods; break;
    case ZYDIS_MNEMONIC_LODSW: size = 2; what = Lods; break;
    case ZYDIS_MNEMONIC_LODSD: what = Lods; break;
    case ZYDIS_MNEMONIC_SCASB: size = 1; what = Scas; break;
    case ZYDIS_MNEMONIC_SCASW: size = 2; what = Scas; break;
    case ZYDIS_MNEMONIC_SCASD: what = Scas; break;
    case ZYDIS_MNEMONIC_CMPSB: size = 1; what = Cmps; break;
    case ZYDIS_MNEMONIC_CMPSW: size = 2; what = Cmps; break;
    default: what = Cmps; break;
    }
    const bool rep = repeats(n), repne = n.i.attributes & ZYDIS_ATTRIB_HAS_REPNE;
    const char* u = U(size * 8);
    const int k = id();
    if (what != Lods) used_ |= 1u << 7;
    if (what == Movs || what == Lods || what == Cmps) used_ |= 1u << 6;
    if (what == Stos || what == Lods || what == Scas) used_ |= 1;
    if (rep) used_ |= 2;
    if (what == Movs) return line(fmt("movs_(M,&edi,&esi,%s,%d,c->df);%s", rep ? "ecx" : "1", size, rep ? "ecx=0;" : ""));
    if (what == Stos) return line(fmt("stos_(M,&edi,%s,eax,%d,c->df);%s", rep ? "ecx" : "1", size, rep ? "ecx=0;" : ""));
    line(fmt("const u32 g%d=c->df?0u-%du:%du;", k, size, size));
    if (what == Lods) {
        if (rep) return trap("rep lods");
        wreg(size == 1 ? ZYDIS_REGISTER_AL : size == 2 ? ZYDIS_REGISTER_AX : ZYDIS_REGISTER_EAX, size * 8, fmt("ld%d(M,esi)", size * 8));
        return line(fmt("esi+=g%d;", k));
    }
    const std::string load = what == Scas ? fmt("a%d=(%s)eax;b%d=ld%d(M,edi);edi+=g%d;", k, u, k, size * 8, k)
                                          : fmt("a%d=ld%d(M,esi);b%d=ld%d(M,edi);esi+=g%d;edi+=g%d;", k, size * 8, k, size * 8, k, k);
    if (!rep) {
        line(fmt("%s a%d,b%d;%s%s r%d=(%s)(a%d-b%d);", u, k, k, load.c_str(), u, k, u, k, k));
    } else {
        // ecx == 0 leaves the flags alone; comparing equal values instead is what every caller expects of an empty string
        line(fmt("%s a%d=0,b%d=0;while(ecx){ecx--;%sif(a%d%sb%d)break;}%s r%d=(%s)(a%d-b%d);", u, k, k, load.c_str(), k, repne ? "==" : "!=", k, u, k, u, k, k));
    }
    auto r = std::make_shared<Rec>();
    r->kind = Rec::Sub; r->bits = size * 8;
    r->a = fmt("a%d", k); r->b = fmt("b%d", k); r->r = fmt("r%d", k);
    set((1 << FLAGS) - 1, r);
}

bool Emitter::fpu() {
    const Insn& n = *in_;
    const uint8_t op = n.i.opcode, mod = n.i.raw.modrm.mod, g = n.i.raw.modrm.reg, rm = n.i.raw.modrm.rm;
    if (n.i.mnemonic == ZYDIS_MNEMONIC_FWAIT) return true;
    const ZydisDecodedOperand* m = nullptr;
    for (int i = 0; i < n.i.operand_count_visible; i++)
        if (is_mem(n.op[i])) m = &n.op[i];
    auto arith = [&](int g, const std::string& a, const std::string& b) {  // a op b
        const char* A = a.c_str(); const char* B = b.c_str();
        switch (g) {
        case 0: return fmt("%s+%s", A, B);
        case 1: return fmt("%s*%s", A, B);
        case 4: return fmt("%s-%s", A, B);
        case 5: return fmt("%s-%s", B, A);
        case 6: return fmt("%s/%s", A, B);
        default: return fmt("%s/%s", B, A);
        }
    };
    if (mod != 3) {
        const std::string a = address(*m);
        const char* A = a.c_str();
        auto fromint = [&](int b) { return io(*m) ? fmt("(double)(%s)%s", S(b), load(*m, b).c_str()) : fmt("(double)(%s)ld%d(M,%s)", S(b), b, A); };
        if (op == 0xD8 || op == 0xDC || op == 0xDA || op == 0xDE) {
            std::string v = op == 0xD8 ? fmt("(double)ldf32(M,%s)", A) : op == 0xDC ? fmt("ldf64(M,%s)", A) : fromint(op == 0xDA ? 32 : 16);
            const std::string s0 = fget(0);
            if (g == 2 || g == 3) { fcom(s0, v); if (g == 3) fpop(); return true; }
            fset(0, arith(g, s0, v));
            return true;
        }
        const int key = (op & 7) << 3 | g;
        switch (key) {
        case 010: fpush(fmt("(double)ldf32(M,%s)", A)); return true;
        case 012: case 013: line(fmt("sdf32(M,%s,(float)%s);", A, fget(0).c_str())); if (g == 3) fpop(); return true;
        case 050: fpush(fmt("ldf64(M,%s)", A)); return true;
        case 052: case 053: line(fmt("sdf64(M,%s,%s);", A, fget(0).c_str())); if (g == 3) fpop(); return true;
        case 015: line(fmt("c->fpcw=ld16(M,%s);", A)); return true;
        case 017: line(fmt("sd16(M,%s,(u16)c->fpcw);", A)); return true;
        case 016:  // fnstenv
            fflush_();
            line(fmt("{u32 e=%s;sd32(M,e,c->fpcw);sd32(M,e+4,fpsw_get(c));sd32(M,e+8,0);sd32(M,e+12,0);sd32(M,e+16,0);sd32(M,e+20,0);sd32(M,e+24,0);}", A));
            return true;
        case 014:  // fldenv
            fflush_();
            line(fmt("{u32 e=%s;c->fpcw=ld16(M,e);u32 s=ld16(M,e+4);c->fpsw=s&0xC7FF;c->fptop=s>>11&7;}", A));
            return true;
        case 030: fpush(fromint(32)); return true;
        case 032: case 033: { std::string s0 = fget(0); store(*m, 32, fmt("(u32)fist32(%s,c->fpcw)", s0.c_str())); if (g == 3) fpop(); return true; }
        case 031: { std::string s0 = fget(0); store(*m, 32, fmt("(u32)fist32(%s,0xC00)", s0.c_str())); fpop(); return true; }
        case 035: fpush(fmt("ld80(M,%s)", A)); return true;
        case 037: line(fmt("sd80(M,%s,%s);", A, fget(0).c_str())); fpop(); return true;
        case 070: fpush(fromint(16)); return true;
        case 072: case 073: { std::string s0 = fget(0); line(fmt("sd16(M,%s,(u16)fist16(%s,c->fpcw));", A, s0.c_str())); if (g == 3) fpop(); return true; }
        case 075: fpush(fmt("(double)(s64)ld64(M,%s)", A)); return true;
        case 077: line(fmt("sd64(M,%s,(u64)fist64(%s,c->fpcw));", A, fget(0).c_str())); fpop(); return true;
        case 051: line(fmt("sd64(M,%s,(u64)fist64(%s,0xC00));", A, fget(0).c_str())); fpop(); return true;
        case 057: line(fmt("sd16(M,%s,(u16)(c->fpsw|((c->fptop+%d)&7)<<11));", A, cur_ & 7)); return true;
        case 056:  // fnsave
            fflush_();
            line(fmt("{u32 e=%s;sd32(M,e,c->fpcw);sd32(M,e+4,fpsw_get(c));sd32(M,e+8,0);sd32(M,e+12,0);sd32(M,e+16,0);sd32(M,e+20,0);sd32(M,e+24,0);"
                     "for(u32 i=0;i<8;i++)sd80(M,e+28+i*10,c->st[(c->fptop+i)&7]);c->fpcw=0x37F;c->fpsw=0;c->fptop=0;}", A));
            return true;
        case 054:  // frstor
            fflush_();
            line(fmt("{u32 e=%s;c->fpcw=ld16(M,e);u32 s=ld16(M,e+4);c->fpsw=s&0xC7FF;c->fptop=s>>11&7;for(u32 i=0;i<8;i++)c->st[(c->fptop+i)&7]=ld80(M,e+28+i*10);}", A));
            return true;
        default: return false;
        }
    }
    switch (op) {
    case 0xD8: {
        const std::string b = fget(rm), a = fget(0);
        if (g == 2 || g == 3) { fcom(a, b); if (g == 3) fpop(); return true; }
        fset(0, arith(g, a, b));
        return true;
    }
    case 0xDC: case 0xDE: {
        if (op == 0xDE && g == 3) { if (rm != 1) return false; const std::string a = fget(0), b = fget(1); fcom(a, b); fpop(); fpop(); return true; }
        if (g == 2 || g == 3) return false;
        // with a register destination sub/subr and div/divr swap places in the encoding
        const int gg = g < 4 ? g : g ^ 1;
        const std::string a = fget(rm), b = fget(0);
        fset(rm, arith(gg, a, b));
        if (op == 0xDE) fpop();
        return true;
    }
    case 0xD9:
        if (g == 0) { const std::string v = fget(rm); fpush(v); return true; }
        if (g == 1) { fswap(rm); return true; }
        switch (g << 3 | rm) {
        case 020: return true;                              // fnop
        case 040: fset(0, "-" + fget(0)); return true;      // fchs
        case 041: fset(0, "fabs(" + fget(0) + ")"); return true;
        case 044: fcom(fget(0), "0.0"); return true;        // ftst
        case 045: { std::string v = fget(0); const int k = id(); line(fmt("u32 w%d=fxam(%s,0);c->fpsw=w%d;", k, v.c_str(), k)); fsw_ = fmt("w%d", k); return true; }
        case 050: fpush("1.0"); return true;
        case 051: fpush("3.321928094887362348"); return true;   // log2(10)
        case 052: fpush("1.442695040888963407"); return true;   // log2(e)
        case 053: fpush("3.141592653589793238"); return true;
        case 054: fpush("0.301029995663981195"); return true;   // log10(2)
        case 055: fpush("0.693147180559945309"); return true;   // ln(2)
        case 056: fpush("0.0"); return true;
        case 060: fset(0, "exp2(" + fget(0) + ")-1.0"); return true;
        case 061: { auto x = fget(0), y = fget(1); fset(1, y + "*log2(" + x + ")"); fpop(); return true; }
        case 062: fset(0, "tan(" + fget(0) + ")"); fpush("1.0"); line("c->fpsw&=~0x400u;"); fsw_.clear(); return true;
        case 063: { auto x = fget(0), y = fget(1); fset(1, "atan2(" + y + "," + x + ")"); fpop(); return true; }
        case 065: case 070: {                                    // fprem1, fprem
            auto a = fget(0), b = fget(1);
            const int k = id();
            line(fmt("u32 w%d=0;double e%d=fprem_(%s,%s,&w%d,%d);c->fpsw=w%d;", k, k, a.c_str(), b.c_str(), k, (g << 3 | rm) == 065, k));
            fset(0, fmt("e%d", k));
            fsw_ = fmt("w%d", k);
            return true;
        }
        case 066: case 067: fflush_(); line(fmt("c->fptop=(c->fptop+%d)&7;", rm == 6 ? 7 : 1)); return true;
        case 071: { auto x = fget(0), y = fget(1); fset(1, y + "*log1p(" + x + ")*1.442695040888963407"); fpop(); return true; }
        case 072: fset(0, "sqrt(" + fget(0) + ")"); return true;
        case 073: { auto v = fget(0); fset(0, "sin(" + v + ")"); fpush("cos(" + v + ")"); line("c->fpsw&=~0x400u;"); fsw_.clear(); return true; }
        case 074: fset(0, "rnd_(" + fget(0) + ",c->fpcw)"); return true;
        case 075: { auto a = fget(0), b = fget(1); fset(0, "ldexp(" + a + ",(int)" + b + ")"); return true; }
        case 076: fset(0, "sin(" + fget(0) + ")"); line("c->fpsw&=~0x400u;"); fsw_.clear(); return true;
        case 077: fset(0, "cos(" + fget(0) + ")"); line("c->fpsw&=~0x400u;"); fsw_.clear(); return true;
        default: return false;
        }
    case 0xDA:
        if (g == 5 && rm == 1) { auto a = fget(0), b = fget(1); fcom(a, b); fpop(); fpop(); return true; }
        if (g < 4) { auto a = fget(0), b = fget(rm); fset(0, fmt("%s?%s:%s", cond(g == 0 ? 2 : g == 1 ? 4 : g == 2 ? 6 : 10).c_str(), b.c_str(), a.c_str())); return true; }
        return false;
    case 0xDB: case 0xDF:
        if (op == 0xDB && g == 4 && rm == 2) { line("c->fpsw=0;"); fsw_.clear(); return true; }             // fnclex
        if (op == 0xDB && g == 4 && rm == 3) { fflush_(); line("c->fpcw=0x37F;c->fpsw=0;c->fptop=0;"); return true; }  // fninit
        if (op == 0xDF && g == 4 && rm == 0) {                                                                // fnstsw ax
            if (!t_) stx(0);
            const std::string s = fsw_.empty() ? "(c->fpsw&0xC7FF)" : fsw_;
            wreg(ZYDIS_REGISTER_AX, 16, fmt("%s|((T%d+%d)&7)<<11", s.c_str(), tn_, cur_ & 7));
            return true;
        }
        if (g == 5 || g == 6) {  // fucomi(p), fcomi(p)
            auto a = fget(0), b = fget(rm);
            const int k = id();
            line(fmt("u32 k%d=fcmp(%s,%s);", k, a.c_str(), b.c_str()));
            auto r = std::make_shared<Rec>();
            r->e[CF] = fmt("(k%d>>8&1)", k); r->e[ZF] = fmt("(k%d>>14&1)", k); r->e[PF] = fmt("(k%d>>10&1)", k); r->e[SF] = r->e[OF] = "0u";
            set((1 << FLAGS) - 1, r);
            if (op == 0xDF) fpop();
            return true;
        }
        if (op == 0xDB && g < 4) { auto a = fget(0), b = fget(rm); fset(0, fmt("%s?%s:%s", cond(g == 0 ? 3 : g == 1 ? 5 : g == 2 ? 7 : 11).c_str(), b.c_str(), a.c_str())); return true; }
        return false;
    case 0xDD:
        switch (g) {
        case 0: return true;  // ffree
        case 2: case 3: { auto v = fget(0); fset(rm, v); if (g == 3) fpop(); return true; }
        case 4: case 5: { auto a = fget(0), b = fget(rm); fcom(a, b); if (g == 5) fpop(); return true; }
        default: return false;
        }
    default: return false;
    }
}

bool Emitter::sse() {
    const Insn& n = *in_;
    const auto &d = n.op[0], &s = n.op[1];
    auto v128 = [&](const ZydisDecodedOperand& o) { return is_xmm(o) ? xr(o) : fmt("ldv128(M,%s)", address(o).c_str()); };
    auto f32 = [&](const ZydisDecodedOperand& o) { return is_xmm(o) ? fmt("xlo(%s)", xr(o).c_str()) : fmt("ldf32(M,%s)", address(o).c_str()); };
    auto s128 = [&](const ZydisDecodedOperand& o) { return is_xmm(o) ? xr(o) : fmt("_mm_set_ss(ldf32(M,%s))", address(o).c_str()); };
    auto ps = [&](const char* f) { auto a = xr(d); line(fmt("%s=%s(%s,%s);", a.c_str(), f, a.c_str(), v128(s).c_str())); return true; };
    auto ss = [&](const char* f) { auto a = xr(d); line(fmt("%s=%s(%s,%s);", a.c_str(), f, a.c_str(), s128(s).c_str())); return true; };
    auto half = [&](bool high) {
        const char* A;
        if (is_mem(d)) { line(fmt("sd64(M,%s,(u64)_mm_cvtsi128_si64(_mm_castps_si128(%s)));", address(d).c_str(), high ? fmt("_mm_movehl_ps(%s,%s)", xr(s).c_str(), xr(s).c_str()).c_str() : xr(s).c_str())); return true; }
        const std::string a = xr(d);
        A = a.c_str();
        const std::string v = fmt("_mm_castsi128_ps(M64(ld64(M,%s)))", address(s).c_str());
        if (high) line(fmt("%s=_mm_movelh_ps(%s,%s);", A, A, v.c_str()));
        else line(fmt("%s=_mm_shuffle_ps(%s,%s,0xE4);", A, v.c_str(), A));
        return true;
    };
    switch (n.i.mnemonic) {
    case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVNTPS:
        if (is_mem(d)) line(fmt("sdv128(M,%s,%s);", address(d).c_str(), xr(s).c_str()));
        else line(fmt("%s=%s;", xr(d).c_str(), v128(s).c_str()));
        return true;
    case ZYDIS_MNEMONIC_MOVSS:
        if (is_mem(d)) line(fmt("sdf32(M,%s,xlo(%s));", address(d).c_str(), xr(s).c_str()));
        else if (is_mem(s)) line(fmt("%s=%s;", xr(d).c_str(), s128(s).c_str()));
        else line(fmt("%s=_mm_move_ss(%s,%s);", xr(d).c_str(), xr(d).c_str(), xr(s).c_str()));
        return true;
    case ZYDIS_MNEMONIC_MOVLPS: return half(false);
    case ZYDIS_MNEMONIC_MOVHPS: return half(true);
    case ZYDIS_MNEMONIC_MOVHLPS: return ps("_mm_movehl_ps");
    case ZYDIS_MNEMONIC_MOVLHPS: return ps("_mm_movelh_ps");
    case ZYDIS_MNEMONIC_ADDPS: return ps("_mm_add_ps");
    case ZYDIS_MNEMONIC_SUBPS: return ps("_mm_sub_ps");
    case ZYDIS_MNEMONIC_MULPS: return ps("_mm_mul_ps");
    case ZYDIS_MNEMONIC_DIVPS: return ps("_mm_div_ps");
    case ZYDIS_MNEMONIC_MINPS: return ps("_mm_min_ps");
    case ZYDIS_MNEMONIC_MAXPS: return ps("_mm_max_ps");
    case ZYDIS_MNEMONIC_ANDPS: return ps("_mm_and_ps");
    case ZYDIS_MNEMONIC_ANDNPS: return ps("_mm_andnot_ps");
    case ZYDIS_MNEMONIC_ORPS: return ps("_mm_or_ps");
    case ZYDIS_MNEMONIC_XORPS: return ps("_mm_xor_ps");
    case ZYDIS_MNEMONIC_UNPCKLPS: return ps("_mm_unpacklo_ps");
    case ZYDIS_MNEMONIC_UNPCKHPS: return ps("_mm_unpackhi_ps");
    case ZYDIS_MNEMONIC_ADDSS: return ss("_mm_add_ss");
    case ZYDIS_MNEMONIC_SUBSS: return ss("_mm_sub_ss");
    case ZYDIS_MNEMONIC_MULSS: return ss("_mm_mul_ss");
    case ZYDIS_MNEMONIC_DIVSS: return ss("_mm_div_ss");
    case ZYDIS_MNEMONIC_MINSS: return ss("_mm_min_ss");
    case ZYDIS_MNEMONIC_MAXSS: return ss("_mm_max_ss");
    case ZYDIS_MNEMONIC_RCPPS: line(fmt("%s=_mm_rcp_ps(%s);", xr(d).c_str(), v128(s).c_str())); return true;
    case ZYDIS_MNEMONIC_RSQRTPS: line(fmt("%s=_mm_rsqrt_ps(%s);", xr(d).c_str(), v128(s).c_str())); return true;
    case ZYDIS_MNEMONIC_SQRTPS: line(fmt("%s=_mm_sqrt_ps(%s);", xr(d).c_str(), v128(s).c_str())); return true;
    case ZYDIS_MNEMONIC_RCPSS: line(fmt("%s=_mm_move_ss(%s,_mm_rcp_ss(%s));", xr(d).c_str(), xr(d).c_str(), s128(s).c_str())); return true;
    case ZYDIS_MNEMONIC_RSQRTSS: line(fmt("%s=_mm_move_ss(%s,_mm_rsqrt_ss(%s));", xr(d).c_str(), xr(d).c_str(), s128(s).c_str())); return true;
    case ZYDIS_MNEMONIC_SQRTSS: line(fmt("%s=_mm_move_ss(%s,_mm_sqrt_ss(%s));", xr(d).c_str(), xr(d).c_str(), s128(s).c_str())); return true;
    case ZYDIS_MNEMONIC_SHUFPS: line(fmt("%s=_mm_shuffle_ps(%s,%s,%u);", xr(d).c_str(), xr(d).c_str(), v128(s).c_str(), uint32_t(n.op[2].imm.value.u) & 0xFF)); return true;
    case ZYDIS_MNEMONIC_COMISS: case ZYDIS_MNEMONIC_UCOMISS: {
        const int k = id();
        line(fmt("u32 k%d=comiss_(%s,%s);", k, f32(d).c_str(), f32(s).c_str()));
        auto r = std::make_shared<Rec>();
        r->e[CF] = fmt("(k%d&1)", k); r->e[ZF] = fmt("(k%d>>6&1)", k); r->e[PF] = fmt("(k%d>>2&1)", k); r->e[SF] = r->e[OF] = "0u";
        set((1 << FLAGS) - 1, r);
        return true;
    }
    case ZYDIS_MNEMONIC_CVTTSS2SI: wr(d, 32, fmt("(u32)_mm_cvttss_si32(%s)", s128(s).c_str())); return true;
    case ZYDIS_MNEMONIC_CVTSS2SI: wr(d, 32, fmt("(u32)_mm_cvtss_si32(%s)", s128(s).c_str())); return true;
    case ZYDIS_MNEMONIC_CVTSI2SS: line(fmt("%s=_mm_cvtsi32_ss(%s,(s32)%s);", xr(d).c_str(), xr(d).c_str(), rd(s, 32).c_str())); return true;
    case ZYDIS_MNEMONIC_MOVMSKPS: wr(d, 32, fmt("(u32)_mm_movemask_ps(%s)", xr(s).c_str())); return true;
    case ZYDIS_MNEMONIC_CVTPS2PI: case ZYDIS_MNEMONIC_CVTTPS2PI:
        if (!is_mm(d)) return false;
        line(fmt("c->mm[%d]=(u64)_mm_cvtsi128_si64(%s(%s));", d.reg.value - ZYDIS_REGISTER_MM0, n.i.mnemonic == ZYDIS_MNEMONIC_CVTPS2PI ? "_mm_cvtps_epi32" : "_mm_cvttps_epi32",
                 is_xmm(s) ? xr(s).c_str() : fmt("_mm_castsi128_ps(M64(ld64(M,%s)))", address(s).c_str()).c_str()));
        return true;
    case ZYDIS_MNEMONIC_LDMXCSR: line(fmt("c->mxcsr=ld32(M,%s);", address(d).c_str())); return true;
    case ZYDIS_MNEMONIC_STMXCSR: line(fmt("sd32(M,%s,c->mxcsr);", address(d).c_str())); return true;
    default: return false;
    }
}

bool Emitter::mmx() {
    const Insn& n = *in_;
    const auto &d = n.op[0], &s = n.op[1];
    auto mm = [&](const ZydisDecodedOperand& o) { return fmt("c->mm[%d]", o.reg.value - ZYDIS_REGISTER_MM0); };
    auto v = [&](const ZydisDecodedOperand& o) { return is_mm(o) ? mm(o) : is_mem(o) ? fmt("ld64(M,%s)", address(o).c_str()) : fmt("%uull", uint32_t(o.imm.value.u)); };
    auto mx = [&](const char* f) { auto a = mm(d); line(fmt("%s=MX(%s,%s,%s);", a.c_str(), f, a.c_str(), v(s).c_str())); return true; };
    auto sh = [&](const char* f) { auto a = mm(d); line(fmt("%s=MXI(%s,%s,(int)%s);", a.c_str(), f, a.c_str(), v(s).c_str())); return true; };
    auto ex = [&](const char* f) { auto a = mm(d); line(fmt("%s=%s(%s,%s);", a.c_str(), f, a.c_str(), v(s).c_str())); return true; };
    if (is_xmm(d) || (n.i.operand_count_visible > 1 && is_xmm(s))) return false;
    switch (n.i.mnemonic) {
    case ZYDIS_MNEMONIC_EMMS: return true;
    case ZYDIS_MNEMONIC_MOVQ: case ZYDIS_MNEMONIC_MOVNTQ:
        if (is_mem(d)) line(fmt("sd64(M,%s,%s);", address(d).c_str(), mm(s).c_str()));
        else line(fmt("%s=%s;", mm(d).c_str(), v(s).c_str()));
        return true;
    case ZYDIS_MNEMONIC_MOVD:
        if (is_mm(d)) line(fmt("%s=%s;", mm(d).c_str(), rd(s, 32).c_str()));
        else wr(d, 32, fmt("(u32)%s", mm(s).c_str()));
        return true;
    case ZYDIS_MNEMONIC_PADDB: return mx("_mm_add_epi8");
    case ZYDIS_MNEMONIC_PADDW: return mx("_mm_add_epi16");
    case ZYDIS_MNEMONIC_PADDD: return mx("_mm_add_epi32");
    case ZYDIS_MNEMONIC_PADDSB: return mx("_mm_adds_epi8");
    case ZYDIS_MNEMONIC_PADDSW: return mx("_mm_adds_epi16");
    case ZYDIS_MNEMONIC_PADDUSB: return mx("_mm_adds_epu8");
    case ZYDIS_MNEMONIC_PADDUSW: return mx("_mm_adds_epu16");
    case ZYDIS_MNEMONIC_PSUBB: return mx("_mm_sub_epi8");
    case ZYDIS_MNEMONIC_PSUBW: return mx("_mm_sub_epi16");
    case ZYDIS_MNEMONIC_PSUBD: return mx("_mm_sub_epi32");
    case ZYDIS_MNEMONIC_PSUBSW: return mx("_mm_subs_epi16");
    case ZYDIS_MNEMONIC_PSUBUSB: return mx("_mm_subs_epu8");
    case ZYDIS_MNEMONIC_PSUBUSW: return mx("_mm_subs_epu16");
    case ZYDIS_MNEMONIC_PMULLW: return mx("_mm_mullo_epi16");
    case ZYDIS_MNEMONIC_PMULHW: return mx("_mm_mulhi_epi16");
    case ZYDIS_MNEMONIC_PMULHUW: return mx("_mm_mulhi_epu16");
    case ZYDIS_MNEMONIC_PMADDWD: return mx("_mm_madd_epi16");
    case ZYDIS_MNEMONIC_PAVGB: return mx("_mm_avg_epu8");
    case ZYDIS_MNEMONIC_PAVGW: return mx("_mm_avg_epu16");
    case ZYDIS_MNEMONIC_PMAXSW: return mx("_mm_max_epi16");
    case ZYDIS_MNEMONIC_PMINSW: return mx("_mm_min_epi16");
    case ZYDIS_MNEMONIC_PMAXUB: return mx("_mm_max_epu8");
    case ZYDIS_MNEMONIC_PMINUB: return mx("_mm_min_epu8");
    case ZYDIS_MNEMONIC_PAND: return mx("_mm_and_si128");
    case ZYDIS_MNEMONIC_PANDN: return mx("_mm_andnot_si128");
    case ZYDIS_MNEMONIC_POR: return mx("_mm_or_si128");
    case ZYDIS_MNEMONIC_PXOR: return mx("_mm_xor_si128");
    case ZYDIS_MNEMONIC_PCMPEQB: return mx("_mm_cmpeq_epi8");
    case ZYDIS_MNEMONIC_PCMPEQW: return mx("_mm_cmpeq_epi16");
    case ZYDIS_MNEMONIC_PCMPEQD: return mx("_mm_cmpeq_epi32");
    case ZYDIS_MNEMONIC_PCMPGTB: return mx("_mm_cmpgt_epi8");
    case ZYDIS_MNEMONIC_PCMPGTW: return mx("_mm_cmpgt_epi16");
    case ZYDIS_MNEMONIC_PCMPGTD: return mx("_mm_cmpgt_epi32");
    case ZYDIS_MNEMONIC_PUNPCKLBW: return mx("_mm_unpacklo_epi8");
    case ZYDIS_MNEMONIC_PUNPCKLWD: return mx("_mm_unpacklo_epi16");
    case ZYDIS_MNEMONIC_PUNPCKLDQ: return mx("_mm_unpacklo_epi32");
    case ZYDIS_MNEMONIC_PUNPCKHBW: case ZYDIS_MNEMONIC_PUNPCKHWD: case ZYDIS_MNEMONIC_PUNPCKHDQ: {
        const char* f = n.i.mnemonic == ZYDIS_MNEMONIC_PUNPCKHBW ? "_mm_unpacklo_epi8" : n.i.mnemonic == ZYDIS_MNEMONIC_PUNPCKHWD ? "_mm_unpacklo_epi16" : "_mm_unpacklo_epi32";
        line(fmt("%s=(u64)_mm_cvtsi128_si64(_mm_srli_si128(%s(M64(%s),M64(%s)),8));", mm(d).c_str(), f, mm(d).c_str(), v(s).c_str()));
        return true;
    }
    case ZYDIS_MNEMONIC_PACKSSDW: return ex("packssdw_");
    case ZYDIS_MNEMONIC_PACKSSWB: return ex("packsswb_");
    case ZYDIS_MNEMONIC_PACKUSWB: return ex("packuswb_");
    case ZYDIS_MNEMONIC_PSLLQ: return ex("shift64l");
    case ZYDIS_MNEMONIC_PSRLQ: return ex("shift64r");
    case ZYDIS_MNEMONIC_PSLLW: return sh("_mm_slli_epi16");
    case ZYDIS_MNEMONIC_PSRLW: return sh("_mm_srli_epi16");
    case ZYDIS_MNEMONIC_PSRAW: return sh("_mm_srai_epi16");
    case ZYDIS_MNEMONIC_PSLLD: return sh("_mm_slli_epi32");
    case ZYDIS_MNEMONIC_PSRLD: return sh("_mm_srli_epi32");
    case ZYDIS_MNEMONIC_PSRAD: return sh("_mm_srai_epi32");
    case ZYDIS_MNEMONIC_PSHUFW: line(fmt("%s=MXI(_mm_shufflelo_epi16,%s,%u);", mm(d).c_str(), v(s).c_str(), uint32_t(n.op[2].imm.value.u) & 0xFF)); return true;
    case ZYDIS_MNEMONIC_PEXTRW: wr(d, 32, fmt("(u32)(%s>>%u&0xFFFF)", mm(s).c_str(), uint32_t(n.op[2].imm.value.u & 3) * 16)); return true;
    case ZYDIS_MNEMONIC_PINSRW: {
        const uint32_t sft = uint32_t(n.op[2].imm.value.u & 3) * 16;
        line(fmt("%s=(%s&~(0xFFFFull<<%u))|(u64)(u16)%s<<%u;", mm(d).c_str(), mm(d).c_str(), sft, is_mem(s) ? load(s, 16).c_str() : reg(s.reg.value, 32).c_str(), sft));
        return true;
    }
    default: return false;
    }
}

bool Emitter::insn() {
    const Insn& n = *in_;
    const auto m = n.i.mnemonic;
    const auto &d = n.op[0], &s = n.op[1];
    if (n.i.address_width != 32) return false;
    const int w = n.i.operand_width;
    const int k = n_ + 1;
    if (n.i.opcode_map == ZYDIS_OPCODE_MAP_DEFAULT && n.i.opcode >= 0xD8 && n.i.opcode <= 0xDF) return fpu();
    // conditional forms: the low opcode bits are the condition
    if (n.i.opcode_map == ZYDIS_OPCODE_MAP_0F && (n.i.opcode & 0xF0) == 0x90) { wr(d, 8, fmt("(u8)(%s)", cond(n.i.opcode & 15).c_str())); return true; }
    if (n.i.opcode_map == ZYDIS_OPCODE_MAP_0F && (n.i.opcode & 0xF0) == 0x40) {
        const std::string v = rd(s, w), c = cond(n.i.opcode & 15);
        wr(d, w, fmt("%s?%s:%s", c.c_str(), v.c_str(), rd(d, w).c_str()));
        return true;
    }
    switch (m) {
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_FWAIT: case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0: case ZYDIS_MNEMONIC_PREFETCHT1:
    case ZYDIS_MNEMONIC_PREFETCHT2: case ZYDIS_MNEMONIC_WBINVD: case ZYDIS_MNEMONIC_INVD: case ZYDIS_MNEMONIC_SFENCE: return true;
    case ZYDIS_MNEMONIC_MOV:
        if ((d.type == ZYDIS_OPERAND_TYPE_REGISTER && d.reg.value >= ZYDIS_REGISTER_ES) || (s.type == ZYDIS_OPERAND_TYPE_REGISTER && s.reg.value >= ZYDIS_REGISTER_ES)) return false;
        wr(d, bits(d), rd(s, bits(d)));
        return true;
    case ZYDIS_MNEMONIC_MOVZX: wr(d, w, fmt("(%s)%s", U(w), rd(s, bits(s)).c_str())); return true;
    case ZYDIS_MNEMONIC_MOVSX: wr(d, w, fmt("(%s)(%s)(%s)%s", U(w), S(w), S(bits(s)), rd(s, bits(s)).c_str())); return true;
    case ZYDIS_MNEMONIC_LEA: wr(d, w, fmt("(%s)(%s)", U(w), address(s, false).c_str())); return true;
    case ZYDIS_MNEMONIC_ADD: alu(0); return true;
    case ZYDIS_MNEMONIC_OR: alu(1); return true;
    case ZYDIS_MNEMONIC_ADC: alu(2); return true;
    case ZYDIS_MNEMONIC_SBB: alu(3); return true;
    case ZYDIS_MNEMONIC_AND: alu(4); return true;
    case ZYDIS_MNEMONIC_SUB: alu(5); return true;
    case ZYDIS_MNEMONIC_XOR: alu(6); return true;
    case ZYDIS_MNEMONIC_CMP: alu(7); return true;
    case ZYDIS_MNEMONIC_NEG: alu(8); return true;
    case ZYDIS_MNEMONIC_INC: alu(9); return true;
    case ZYDIS_MNEMONIC_DEC: alu(10); return true;
    case ZYDIS_MNEMONIC_TEST: alu(11); return true;
    case ZYDIS_MNEMONIC_NOT: wr(d, bits(d), fmt("(%s)~%s", U(bits(d)), rd(d, bits(d)).c_str())); return true;
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL:
    case ZYDIS_MNEMONIC_RCR: case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: shift(); return true;
    case ZYDIS_MNEMONIC_PUSH: {
        if (d.type == ZYDIS_OPERAND_TYPE_REGISTER && d.reg.value >= ZYDIS_REGISTER_ES) return false;
        const std::string v = d.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? fmt("0x%Xu", uint32_t(d.imm.value.s)) : rd(d, w);
        if (w == 16) line(fmt("{u16 t=%s;esp-=2;sd16(M,esp,t);}", v.c_str()));
        else if (d.type == ZYDIS_OPERAND_TYPE_REGISTER && v != "esp") line(fmt("esp-=4;sd32(M,esp,%s);", v.c_str()));
        else line(fmt("{u32 t=%s;esp-=4;sd32(M,esp,t);}", v.c_str()));
        return true;
    }
    case ZYDIS_MNEMONIC_POP:
        if (d.type == ZYDIS_OPERAND_TYPE_REGISTER && d.reg.value >= ZYDIS_REGISTER_ES) return false;
        line(fmt("u%d p%d=ld%d(M,esp);esp+=%d;", w, k, w, w / 8));
        id();
        wr(d, w, fmt("p%d", k));
        return true;
    case ZYDIS_MNEMONIC_PUSHAD:
        used_ = 0xFF;
        line("{u32 t=esp;sd32(M,t-4,eax);sd32(M,t-8,ecx);sd32(M,t-12,edx);sd32(M,t-16,ebx);sd32(M,t-20,t);sd32(M,t-24,ebp);sd32(M,t-28,esi);sd32(M,t-32,edi);esp=t-32;}");
        return true;
    case ZYDIS_MNEMONIC_POPAD:
        used_ = 0xFF;
        line("edi=ld32(M,esp);esi=ld32(M,esp+4);ebp=ld32(M,esp+8);ebx=ld32(M,esp+16);edx=ld32(M,esp+20);ecx=ld32(M,esp+24);eax=ld32(M,esp+28);esp+=32;");
        return true;
    case ZYDIS_MNEMONIC_PUSHFD:
        line(fmt("{u32 t=2u|(u32)%s|(u32)%s<<2|(u32)%s<<6|(u32)%s<<7|c->iflag<<9|c->df<<10|(u32)%s<<11;esp-=4;sd32(M,esp,t);}", flag(CF).c_str(), flag(PF).c_str(), flag(ZF).c_str(),
                 flag(SF).c_str(), flag(OF).c_str()));
        return true;
    case ZYDIS_MNEMONIC_POPFD:
        set((1 << FLAGS) - 1, nullptr);
        line("{u32 t=ld32(M,esp);esp+=4;cf=t&1;pf=t>>2&1;zf=t>>6&1;sf=t>>7&1;of=t>>11&1;c->iflag=t>>9&1;c->df=t>>10&1;}");
        return true;
    case ZYDIS_MNEMONIC_SAHF: {
        line(fmt("u32 k%d=eax>>8;", k));
        id();
        used_ |= 1;
        auto r = std::make_shared<Rec>();
        r->e[CF] = fmt("(k%d&1)", k); r->e[PF] = fmt("(k%d>>2&1)", k); r->e[ZF] = fmt("(k%d>>6&1)", k); r->e[SF] = fmt("(k%d>>7&1)", k);
        set(1 << CF | 1 << PF | 1 << ZF | 1 << SF, r);
        return true;
    }
    case ZYDIS_MNEMONIC_LAHF: wreg(ZYDIS_REGISTER_AH, 8, fmt("2|%s|%s<<2|%s<<6|%s<<7", flag(CF).c_str(), flag(PF).c_str(), flag(ZF).c_str(), flag(SF).c_str())); return true;
    case ZYDIS_MNEMONIC_LEAVE: used_ |= 1u << 5; line("esp=ebp;ebp=ld32(M,esp);esp+=4;"); return true;
    case ZYDIS_MNEMONIC_ENTER:
        if (n.op[1].imm.value.u) return false;
        used_ |= 1u << 5;
        line(fmt("esp-=4;sd32(M,esp,ebp);ebp=esp;esp-=%u;", uint32_t(d.imm.value.u)));
        return true;
    case ZYDIS_MNEMONIC_CDQ: used_ |= 5; line("edx=(u32)((s32)eax>>31);"); return true;
    case ZYDIS_MNEMONIC_CWD: used_ |= 5; wreg(ZYDIS_REGISTER_DX, 16, "(s16)eax<0?0xFFFF:0"); return true;
    case ZYDIS_MNEMONIC_CWDE: used_ |= 1; line("eax=(u32)(s32)(s16)eax;"); return true;
    case ZYDIS_MNEMONIC_CBW: wreg(ZYDIS_REGISTER_AX, 16, "(u16)(s16)(s8)eax"); return true;
    case ZYDIS_MNEMONIC_XCHG: {
        const int b = bits(d);
        line(fmt("%s p%d=%s;", U(b), k, rd(d, b).c_str()));
        id();
        wr(d, b, rd(s, b));
        wr(s, b, fmt("p%d", k));
        return true;
    }
    case ZYDIS_MNEMONIC_BSWAP: wr(d, 32, fmt("__builtin_bswap32(%s)", rd(d, 32).c_str())); return true;
    case ZYDIS_MNEMONIC_XLAT: used_ |= 9; wreg(ZYDIS_REGISTER_AL, 8, "ld8(M,ebx+(u8)eax)"); return true;
    case ZYDIS_MNEMONIC_XADD: {
        const int b = bits(d);
        const std::string A = fmt("a%d", k), B = fmt("b%d", k), R = fmt("r%d", k);
        id();
        line(fmt("%s %s=%s,%s=%s,%s=(%s)(%s+%s);", U(b), A.c_str(), rd(d, b).c_str(), B.c_str(), rd(s, b).c_str(), R.c_str(), U(b), A.c_str(), B.c_str()));
        wr(s, b, A);
        wr(d, b, R);
        auto r = std::make_shared<Rec>();
        r->bits = b; r->r = R; r->e[CF] = fmt("(%s<%s)", R.c_str(), A.c_str()); r->e[OF] = fmt("((~(%s^%s)&(%s^%s))>>%d&1)", A.c_str(), B.c_str(), A.c_str(), R.c_str(), b - 1);
        set((1 << FLAGS) - 1, r);
        return true;
    }
    case ZYDIS_MNEMONIC_CMPXCHG: {
        const int b = bits(d);
        const std::string A = fmt("a%d", k), B = fmt("b%d", k), R = fmt("r%d", k);
        id();
        used_ |= 1;
        line(fmt("%s %s=(%s)eax,%s=%s,%s=(%s)(%s-%s);", U(b), A.c_str(), U(b), B.c_str(), rd(d, b).c_str(), R.c_str(), U(b), A.c_str(), B.c_str()));
        line(fmt("if(%s==%s){", A.c_str(), B.c_str()));
        wr(d, b, rd(s, b));
        line("}else{");
        wreg(b == 8 ? ZYDIS_REGISTER_AL : b == 16 ? ZYDIS_REGISTER_AX : ZYDIS_REGISTER_EAX, b, B);
        line("}");
        auto r = std::make_shared<Rec>();
        r->kind = Rec::Sub; r->bits = b; r->a = A; r->b = B; r->r = R;
        set((1 << FLAGS) - 1, r);
        return true;
    }
    case ZYDIS_MNEMONIC_MUL: case ZYDIS_MNEMONIC_IMUL: {
        const bool sg = m == ZYDIS_MNEMONIC_IMUL;
        const int b = bits(d);
        const std::string Q = fmt("q%d", k);
        id();
        const char* t = sg ? S(b) : U(b);
        const char* wide = sg ? "s64" : "u64";
        auto r = std::make_shared<Rec>();
        r->bits = b;
        const bool one = n.i.opcode == 0xF6 || n.i.opcode == 0xF7;
        if (!one) {
            const auto &x = n.i.operand_count_visible == 3 ? n.op[1] : n.op[0], &y = n.i.operand_count_visible == 3 ? n.op[2] : n.op[1];
            line(fmt("s64 %s=(s64)(%s)%s*(%s)%s;", Q.c_str(), t, rd(x, b).c_str(), t, rd(y, b).c_str()));
            wr(d, b, fmt("(%s)%s", U(b), Q.c_str()));
        } else {
            used_ |= 1;
            line(fmt("%s %s=(%s)(%s)eax*(%s)%s;", wide, Q.c_str(), wide, t, t, rd(d, b).c_str()));
            if (b == 8) wreg(ZYDIS_REGISTER_AX, 16, fmt("(u16)%s", Q.c_str()));
            else if (b == 16) { wreg(ZYDIS_REGISTER_AX, 16, fmt("(u16)%s", Q.c_str())); wreg(ZYDIS_REGISTER_DX, 16, fmt("(u16)(%s>>16)", Q.c_str())); }
            else { used_ |= 4; line(fmt("eax=(u32)%s;edx=(u32)(%s>>32);", Q.c_str(), Q.c_str())); }
        }
        r->r = fmt("(%s)%s", U(b), Q.c_str());
        r->e[CF] = r->e[OF] = fmt("(%s!=(%s)%s)", Q.c_str(), t, Q.c_str());
        set((1 << FLAGS) - 1, r);
        return true;
    }
    case ZYDIS_MNEMONIC_DIV: case ZYDIS_MNEMONIC_IDIV: {
        const bool sg = m == ZYDIS_MNEMONIC_IDIV;
        const int b = bits(d);
        const char* t = sg ? S(b) : U(b);
        const char* wide = sg ? "s64" : "u64";
        id();
        used_ |= b == 8 ? 1 : 5;
        const std::string num = b == 8 ? fmt("(%s)eax", sg ? "s16" : "u16") : b == 16 ? fmt("(%s)(edx<<16|(u16)eax)", sg ? "s32" : "u32") : fmt("(%s)((u64)edx<<32|eax)", wide);
        line(fmt("%s q%d=%s,v%d=(%s)%s;if(!v%d){", wide, k, num.c_str(), k, t, rd(d, b).c_str(), k));
        trap("division by zero");
        traps--;
        line(fmt("v%d=1;}%s dv%d=q%d/v%d,m%d=q%d%%v%d;", k, wide, k, k, k, k, k, k));
        if (b == 8) wreg(ZYDIS_REGISTER_AX, 16, fmt("(u16)((u8)dv%d|(u16)(u8)m%d<<8)", k, k));
        else if (b == 16) { wreg(ZYDIS_REGISTER_AX, 16, fmt("(u16)dv%d", k)); wreg(ZYDIS_REGISTER_DX, 16, fmt("(u16)m%d", k)); }
        else line(fmt("eax=(u32)dv%d;edx=(u32)m%d;", k, k));
        set((1 << FLAGS) - 1, nullptr);
        return true;
    }
    case ZYDIS_MNEMONIC_BSF: case ZYDIS_MNEMONIC_BSR: {
        id();
        line(fmt("u32 a%d=%s;", k, rd(s, w).c_str()));
        wr(d, w, fmt("a%d?(u32)(%s):%s", k, m == ZYDIS_MNEMONIC_BSF ? fmt("__builtin_ctz(a%d)", k).c_str() : fmt("31-__builtin_clz(a%d)", k).c_str(), rd(d, w).c_str()));
        auto r = std::make_shared<Rec>();
        r->r = fmt("a%d", k);
        set((1 << FLAGS) - 1, r);
        return true;
    }
    case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC: {
        const int b = bits(d);
        id();
        line(fmt("u32 i%d=%s;", k, rd(s, b).c_str()));
        std::string at;
        if (is_mem(d)) {
            line(fmt("u32 h%d=%s%s;", k, address(d).c_str(), s.type == ZYDIS_OPERAND_TYPE_REGISTER ? fmt("+((s32)i%d>>5)*4", k).c_str() : ""));
            line(fmt("u32 a%d=ld32(M,h%d);", k, k));
        } else line(fmt("u32 a%d=%s;", k, rd(d, b).c_str()));
        line(fmt("u32 k%d=a%d>>(i%d&%d)&1;", k, k, k, b - 1));
        if (m != ZYDIS_MNEMONIC_BT) {
            const std::string v = fmt(m == ZYDIS_MNEMONIC_BTS ? "a%d|1u<<(i%d&%d)" : m == ZYDIS_MNEMONIC_BTR ? "a%d&~(1u<<(i%d&%d))" : "a%d^1u<<(i%d&%d)", k, k, b - 1);
            if (is_mem(d)) line(fmt("sd32(M,h%d,%s);", k, v.c_str()));
            else wr(d, b, v);
        }
        auto r = std::make_shared<Rec>();
        r->e[CF] = fmt("k%d", k);
        set(1 << CF, r);
        return true;
    }
    case ZYDIS_MNEMONIC_CLC: case ZYDIS_MNEMONIC_STC: case ZYDIS_MNEMONIC_CMC: {
        id();
        line(fmt("u32 k%d=%s;", k, m == ZYDIS_MNEMONIC_CLC ? "0" : m == ZYDIS_MNEMONIC_STC ? "1" : fmt("!%s", flag(CF).c_str()).c_str()));
        auto r = std::make_shared<Rec>();
        r->e[CF] = fmt("k%d", k);
        set(1 << CF, r);
        return true;
    }
    case ZYDIS_MNEMONIC_CLD: line("c->df=0;"); return true;
    case ZYDIS_MNEMONIC_STD: line("c->df=1;"); return true;
    case ZYDIS_MNEMONIC_IN: wr(d, bits(d), fmt("duke_host->port_in(c,(u16)%s,%d)", rd(s, bits(s)).c_str(), bits(d) / 8)); return true;
    case ZYDIS_MNEMONIC_OUT: line(fmt("duke_host->port_out(c,(u16)%s,%s,%d);", rd(d, bits(d)).c_str(), rd(s, bits(s)).c_str(), bits(s) / 8)); return true;
    case ZYDIS_MNEMONIC_CLI: line("c->iflag=0;"); return true;
    case ZYDIS_MNEMONIC_STI: line("c->iflag=1;"); return true;
    case ZYDIS_MNEMONIC_RDTSC: used_ |= 5; line("{u64 t=duke_host->rdtsc();eax=(u32)t;edx=(u32)(t>>32);}"); return true;
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD: case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW:
    case ZYDIS_MNEMONIC_SCASD: case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: string_op(); return true;
    case ZYDIS_MNEMONIC_MOVSD: case ZYDIS_MNEMONIC_CMPSD:
        if (n.i.opcode_map != ZYDIS_OPCODE_MAP_DEFAULT) return false;
        string_op();
        return true;
    default: break;
    }
    if (n.i.meta.isa_set == ZYDIS_ISA_SET_SSE || (n.i.operand_count_visible && is_xmm(d)) || (n.i.operand_count_visible > 1 && is_xmm(s)))
        if (sse()) return true;
    return mmx();
}

void Emitter::block(const Block& b) {
    o_ += fmt("L_%X:{\n", b.start);
    for (auto& s : src_) s = nullptr;
    fp_.clear(); cur_ = 0; t_ = false; fsw_.clear();
    // flags wanted after each instruction
    std::vector<uint32_t> after(b.insns.size());
    uint32_t l = live_out_[b.start];
    for (size_t i = b.insns.size(); i-- > 0;) { after[i] = l; l = (l & ~kills(*b.insns[i])) | reads(*b.insns[i]); }
    bool ended = false;
    for (size_t i = 0; i < b.insns.size(); i++) {
        in_ = b.insns[i];
        const Insn& n = *in_;
        live_after_ = after[i];
        if (std::find(an_.cfg.probes.begin(), an_.cfg.probes.end(), n.va) != an_.cfg.probes.end()) {
            fflush_();
            line(fmt("SAVE;duke_host->probe(c,0x%Xu);LOAD;", n.va));
        }
        const auto m = n.i.mnemonic;
        const bool rel = n.i.operand_count_visible && n.op[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && n.op[0].imm.is_relative;
        const uint32_t target = rel ? n.next() + uint32_t(n.op[0].imm.value.s) : 0;
        if (n.i.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) { fflush_(); trap("far jump"); line("return;"); ended = true; break; }
        if (n.i.meta.category == ZYDIS_CATEGORY_CALL) {
            std::string t;
            if (!rel) { t = fmt("t%d", id()); line(fmt("u32 %s=%s;", t.c_str(), rd(n.op[0], 32).c_str())); }
            fflush_();
            line(fmt("esp-=4;sd32(M,esp,0x%Xu);", n.next()));
            if (rel) call(target);
            else line(fmt("SAVE;DUKE_CALLT(%s);LOAD;", t.c_str()));
            for (auto& s : src_) s = nullptr;
            continue;
        }
        if (m == ZYDIS_MNEMONIC_RET) {
            fflush_();
            const uint32_t extra = n.i.operand_count_visible && n.op[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? uint32_t(n.op[0].imm.value.u) : 0;
            line(fmt("esp+=%u;SAVE;return;", 4 + extra));
            ended = true;
            break;
        }
        if (m == ZYDIS_MNEMONIC_JMP) {
            std::string t;
            if (!rel) { t = fmt("t%d", id()); line(fmt("u32 %s=%s;", t.c_str(), rd(n.op[0], 32).c_str())); }
            fflush_();
            settle(live_out_[b.start]);
            if (rel) jump("", target);
            else {
                auto it = an_.tables.find(n.va);
                if (it != an_.tables.end() && !it->second.empty()) {
                    bool back = false;
                    for (uint32_t x : it->second) back |= x <= n.va;
                    if (back) line("POLL;");
                    line(fmt("switch(%s){", t.c_str()));
                    for (uint32_t x : it->second)
                        if (f_.blocks.count(x)) line(fmt("case 0x%Xu:goto L_%X;", x, x));
                    line("}");
                }
                line(fmt("SAVE;duke_host->call(c,%s);return;", t.c_str()));
            }
            ended = true;
            break;
        }
        if (n.i.meta.category == ZYDIS_CATEGORY_COND_BR) {
            std::string c;
            if (m == ZYDIS_MNEMONIC_JECXZ) { used_ |= 2; c = "ecx==0"; }
            else if (m == ZYDIS_MNEMONIC_JCXZ) { used_ |= 2; c = "(u16)ecx==0"; }
            else if (m == ZYDIS_MNEMONIC_LOOP) { used_ |= 2; c = "--ecx!=0"; }
            else if (m == ZYDIS_MNEMONIC_LOOPE) { used_ |= 2; c = fmt("(--ecx!=0)&%s", flag(ZF).c_str()); }
            else if (m == ZYDIS_MNEMONIC_LOOPNE) { used_ |= 2; c = fmt("(--ecx!=0)&!%s", flag(ZF).c_str()); }
            else c = cond(n.i.opcode & 15);
            fflush_();
            if (live_out_[b.start]) {  // conditions refer to the operands, not to the variables being settled, unless they already do
                const int k = id();
                line(fmt("const u32 j%d=%s;", k, c.c_str()));
                c = fmt("j%d", k);
                settle(live_out_[b.start]);
            }
            jump(c, target);
            continue;
        }
        if (m == ZYDIS_MNEMONIC_INT3 || m == ZYDIS_MNEMONIC_UD2 || m == ZYDIS_MNEMONIC_HLT || m == ZYDIS_MNEMONIC_IRETD) {
            fflush_();
            trap(ZydisMnemonicGetString(m));
            line("return;");
            ended = true;
            break;
        }
        if (!insn()) { fflush_(); trap(ZydisMnemonicGetString(m)); }
    }
    if (!ended) {
        fflush_();
        settle(live_out_[b.start]);
        if (f_.blocks.count(b.end)) line(fmt("goto L_%X;", b.end));
        else if (an_.functions.count(b.end)) leave_to(b.end);
        else { trap("the code ends here"); line("return;"); }
    }
    o_ += "}\n";
}

std::string Emitter::run() {
    liveness();
    for (auto& [a, b] : f_.blocks) block(b);
    std::string s, save, load;
    for (int i = 0; i < 8; i++)
        if (used_ >> i & 1) {
            s += fmt("%s%s=c->r[%d]", s.empty() ? "u32 " : ",", kReg[i], i);
            save += fmt("c->r[%d]=%s;", i, kReg[i]);
            load += fmt("%s=c->r[%d];", kReg[i], i);
        }
    s += ";\n";
    for (int i = 0; i < 8; i++)
        if (xused_ >> i & 1) {
            s += fmt("__m128 x%d=c->x[%d];", i, i);
            save += fmt("c->x[%d]=x%d;", i, i);
            load += fmt("x%d=c->x[%d];", i, i);
        }
    std::string h = fmt("#define SAVE %s\n#define LOAD %s\nvoid f_%08X(DukeCtx* c){\nu8* const M=c->mem;", save.c_str(), load.c_str(), f_.entry);
    h += s + "u32 cf=0,zf=0,sf=0,of=0,pf=0;(void)M;(void)cf;(void)zf;(void)sf;(void)of;(void)pf;\n";
    if (f_.blocks.empty() || f_.blocks.begin()->first != f_.entry) h += fmt("goto L_%X;\n", f_.entry);
    return h + o_ + "}\n#undef SAVE\n#undef LOAD\n";
}

}  // namespace

bool emit(Analysis& an, const std::string& dir, int shards) {
    namespace fs = std::filesystem;
    const fs::path d(reinterpret_cast<const char8_t*>(dir.c_str()));
    std::error_code ec;
    fs::create_directories(d, ec);
    auto put = [&](const std::string& name, const std::string& text) {
        std::ofstream f(d / name, std::ios::binary);
        f << text;
        return bool(f);
    };
    std::string h = "#define DUKE_GUEST_CODE\n#include <dukebox/guest.h>\n#define TAIL __attribute__((musttail)) return\n"
                    "#define POLL if(UNLIKELY(duke_poll)){SAVE;duke_host->poll(c);LOAD;}\n";
    for (auto& [a, f] : an.functions) h += fmt("void f_%08X(DukeCtx*);\n", a);
    if (!put("game.h", h)) return false;
    size_t total = 0, traps = 0, done = 0;
    for (auto& [a, f] : an.functions)
        for (auto& [x, b] : f.blocks) total += b.insns.size();
    int shard = 0;
    const std::string top = "#include \"game.h\"\n";
    std::string text = top;
    for (auto& [a, f] : an.functions) {
        Emitter e(an, f);
        text += e.run();
        traps += e.traps;
        for (auto& [x, b] : f.blocks) done += b.insns.size();
        if (done * size_t(shards) >= total * size_t(shard + 1)) {
            if (!put(fmt("game_%03d.c", shard), text)) return false;
            text = top;
            shard++;
        }
    }
    if (text.size() > top.size() && !put(fmt("game_%03d.c", shard++), text)) return false;
    std::string t = top + "const DukeHost* duke_host;\nvolatile u32 duke_poll;\nstatic const DukeFunc funcs[]={\n";
    for (auto& [a, f] : an.functions) t += fmt("{0x%Xu,f_%08X},\n", a, a);
    t += "};\nstatic const u32 hooks[]={";
    for (uint32_t h : an.cfg.hooks) t += fmt("0x%Xu,", h);
    t += "0};\nstatic const DukeSymbol symbols[]={\n";
    for (auto& [n, a] : an.cfg.names) t += fmt("{\"%s\",0x%Xu},\n", n.c_str(), a);
    t += fmt("{0,0}};\nstatic const DukeGame game={DUKE_ABI,\"%s\",0x%llXull,funcs,%zu,hooks,%zu,&duke_host,&duke_poll,symbols,%zu,%d};\n"
             "#ifdef _WIN32\n__declspec(dllexport)\n#else\n__attribute__((visibility(\"default\")))\n#endif\nconst DukeGame* duke_game(void){return &game;}\n",
             an.cfg.id.c_str(), (unsigned long long)an.xbe.code_hash(an.cfg.sections), an.functions.size(), an.cfg.hooks.size(), an.cfg.names.size(), an.cfg.d3d_build);
    if (!put("game_table.c", t)) return false;
    std::printf("%d files, %zu instructions, %zu not translated (they stop the game if reached)\n", shard + 1, done, traps);
    return true;
}

}  // namespace duke
