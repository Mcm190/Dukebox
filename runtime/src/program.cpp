// The translated program: loading, calls from guest to host and back, hooks, hardware registers.
#include <dukebox/runtime.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <unordered_map>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <signal.h>

#include <csignal>
#endif

#include "kernel.h"
#include "threads.h"

namespace duke {

volatile u32* poll_flag = nullptr;
std::function<void(const std::string&)> on_fatal;
bool trace_kernel = false;
static DukeHost host_table;
static u32 image_lo = 0, image_hi = 0;
static std::vector<DukeFn> table;       // by address, from image_lo
static std::unordered_map<u32, Hook> hooks, probes;
static std::unordered_map<u32, DukeFn> originals;
static std::vector<u32> hookable;

static std::FILE* log_file = nullptr;
void log_to(const std::string& file) {
#ifdef _WIN32
    log_file = _wfopen(std::filesystem::path(reinterpret_cast<const char8_t*>(file.c_str())).c_str(), L"wb");
#else
    log_file = std::fopen(file.c_str(), "wb");
#endif
}
void log(const char* f, ...) {
    for (std::FILE* to : {stderr, log_file}) {
        if (!to) continue;
        va_list v;
        va_start(v, f);
        std::vfprintf(to, f, v);
        va_end(v);
        std::fputc('\n', to);
        std::fflush(to);
    }
}

std::string callers(const DukeCtx* c, u32 most) {
    if (!c && current()) c = &current()->c;
    if (!c) return {};
    // Return addresses are what the stack holds that points behind a call.
    const u32 sp = c->r[DUKE_ESP] & ~3u;
    std::string s;
    for (u32 i = 0, shown = 0; i < 1024 && shown < most && u64(sp) + i * 4 + 4 < kRam && sp >= 0x10000; i++) {
        const u32 v = r32(sp + i * 4);
        if (v <= image_lo + 8 || v >= image_hi) continue;
        const u8* p = ptr(v);
        if (p[-5] == 0xE8 || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) || (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10)) {
            char b[16];
            std::snprintf(b, sizeof b, " %X", v);
            s += b;
            shown++;
        }
    }
    return s;
}
static void trace_stack(DukeCtx* c) {
    if (!c) return;
    log("guest registers: eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X", c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7]);
    log("guest stack:%s", callers(c, 24).c_str());
}

void fatal(const char* f, ...) {
    char b[1024];
    va_list v;
    va_start(v, f);
    std::vsnprintf(b, sizeof b, f, v);
    va_end(v);
    log("fatal: %s", b);
    if (current()) trace_stack(&current()->c);
    if (on_fatal) on_fatal(b);
    std::fflush(nullptr);
    std::_Exit(5);
}

// A crash in translated code says where the game was.
#ifdef _WIN32
static LONG WINAPI on_crash(EXCEPTION_POINTERS* e) {
    if (current() && e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) fatal("The game used memory it does not have (%08X)", u32(e->ExceptionRecord->ExceptionInformation[1] - uintptr_t(mem)));
    return EXCEPTION_CONTINUE_SEARCH;
}
void catch_crashes() { SetUnhandledExceptionFilter(on_crash); }
#else
static void on_crash(int sig, siginfo_t* i, void*) {
    std::signal(sig, SIG_DFL);
    if (current()) fatal("The game used memory it does not have (%08X)", u32(uintptr_t(i->si_addr) - uintptr_t(mem)));
}
void catch_crashes() {
    struct sigaction a{};
    a.sa_sigaction = on_crash;
    a.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &a, nullptr);
    sigaction(SIGBUS, &a, nullptr);
}
#endif

// ---- calls ----
static void call(DukeCtx* c, u32 t) {
    if (t - image_lo < u32(table.size())) {
        if (DukeFn f = table[t - image_lo]) return f(c);
        if (auto h = hooks.find(t); h != hooks.end()) return h->second(c);
    } else if (t - kKernelBase < kKernelSize) {
        return kernel_call(c, (t - kKernelBase) / 4);
    }
    trace_stack(c);
    fatal("Call to %08X, which is not translated (from %08X)", t, r32(c->r[DUKE_ESP]));
}

u32 guest_call(DukeCtx* c, u32 addr, std::initializer_list<u32> args, u32 ecx, u32 edx) {
    const u32 sp = c->r[DUKE_ESP];
    for (auto a = args.end(); a != args.begin();) w32(c->r[DUKE_ESP] -= 4, *--a);
    w32(c->r[DUKE_ESP] -= 4, 0xDEAD0000);
    c->r[DUKE_ECX] = ecx;
    c->r[DUKE_EDX] = edx;
    call(c, addr);
    c->r[DUKE_ESP] = sp;
    return c->r[DUKE_EAX];
}

void hook(u32 addr, Hook fn) {
    if (std::find(hookable.begin(), hookable.end(), addr) == hookable.end()) log("hook at %08X: not listed in the translator's configuration, direct calls will miss it", addr);
    originals.try_emplace(addr, table.at(addr - image_lo));
    table.at(addr - image_lo) = nullptr;
    hooks[addr] = std::move(fn);
}
void replace(u32 addr, DukeFn fn) {
    if (!std::binary_search(hookable.begin(), hookable.end(), addr)) log("replacement at %08X: not listed in the translator's configuration, direct calls will miss it", addr);
    originals.try_emplace(addr, table.at(addr - image_lo));
    table.at(addr - image_lo) = fn;
}
static std::unordered_map<std::string, u32> names;
static int d3d_version;
u32 symbol(const char* name) { auto i = names.find(name); return i == names.end() ? 0 : i->second; }
int d3d_build() { return d3d_version; }
void probe(u32 addr, Hook fn) { probes[addr] = std::move(fn); }
DukeFn original(u32 addr) {
    auto it = originals.find(addr);
    return it != originals.end() ? it->second : table.at(addr - image_lo);
}

static void probe_hit(DukeCtx* c, u32 addr) {
    if (auto p = probes.find(addr); p != probes.end()) p->second(c);
}

static void trap(DukeCtx* c, u32 addr, const char* what) {
    trace_stack(c);
    fatal("The game stopped at %08X (%s)", addr, what);
}

// ---- hardware registers ----
static std::vector<IoRange> io;
void map_io(IoRange r) { io.push_back(std::move(r)); }
static u32 io_read(DukeCtx*, u32 a, int size) {
    for (auto& r : io) if (a - r.base < r.size) return r.read(a - r.base, size);
    return 0;
}
static void io_write(DukeCtx*, u32 a, u32 v, int size) {
    for (auto& r : io) if (a - r.base < r.size) return r.write(a - r.base, v, size);
}
static u32 port_in(DukeCtx*, u32, int) { return 0; }
static void port_out(DukeCtx*, u32, u32, int) {}
static u64 rdtsc() {
    const u64 n = now_ns();
    return n / 1000000000 * kTscHz + n % 1000000000 * kTscHz / 1000000000;
}

void bind_game(const DukeGame* g) {
    host_table = {DUKE_ABI, call, poll_from_guest, probe_hit, trap, io_read, io_write, rdtsc, port_in, port_out};
    *g->host = &host_table;
    poll_flag = g->poll;
    image_lo = g->funcs[0].addr;
    image_hi = g->funcs[g->func_count - 1].addr + 1;
    table.assign(image_hi - image_lo, nullptr);
    for (u32 i = 0; i < g->func_count; i++) table[g->funcs[i].addr - image_lo] = g->funcs[i].fn;
    hookable.assign(g->hooks, g->hooks + g->hook_count);
    std::sort(hookable.begin(), hookable.end());
    for (u32 i = 0; i < g->symbol_count; i++) names[g->symbols[i].name] = g->symbols[i].addr;
    d3d_version = int(g->d3d_build);
}

// ---- the executable ----
static u32 u32at(const std::vector<u8>& f, size_t o) {
    u32 v = 0;
    if (o + 4 <= f.size()) memcpy(&v, &f[o], 4);
    return v;
}

std::string load_xbe(const std::vector<u8>& f, Program* p) {
    if (f.size() < 0x178 || memcmp(f.data(), "XBEH", 4) != 0) return "That is not an Xbox executable.";
    const u32 base = u32at(f, 0x104), headers = u32at(f, 0x108), size = u32at(f, 0x10C);
    if (base != 0x10000 || headers > f.size() || size > (32u << 20)) return "The Xbox executable is damaged.";
    const u32 at = pages_alloc(size, 0x1000, base, base + size + 0xFFF, false);
    if (at != base) return "No room for the Xbox executable.";
    memset(ptr(base), 0, size);
    memcpy(ptr(base), f.data(), headers);
    const u32 n = u32at(f, 0x11C), table_at = u32at(f, 0x120) - base;
    for (u32 i = 0; i < n; i++) {
        const u32 o = table_at + i * 56, va = u32at(f, o + 4), vs = u32at(f, o + 8), raw = u32at(f, o + 12), rs = std::min(u32at(f, o + 16), vs);
        if (va < base || u64(va) + vs > u64(base) + size || u64(raw) + rs > f.size()) return "The Xbox executable is damaged.";
        memcpy(ptr(va), &f[raw], rs);
        w32(base + table_at + i * 56 + 24, 1);  // section reference count: loaded
    }
    p->entry = u32at(f, 0x128) ^ 0xA8FC57AB;
    p->thunks = u32at(f, 0x158) ^ 0x5B6D40B6;
    if (p->entry - base >= size) { p->entry = u32at(f, 0x128) ^ 0x94859D4B; p->thunks = u32at(f, 0x158) ^ 0xEFB1F152; }
    if (p->entry - base >= size || p->thunks - base >= size) return "The Xbox executable can't be read.";
    p->tls = u32at(f, 0x12C);
    p->stack = u32at(f, 0x130);
    const u32 cert = u32at(f, 0x118) - base;
    p->title_id = u32at(f, cert + 8);
    for (int i = 0; i < 40; i++) {
        const u8 ch = cert + 12 + u32(i) * 2 < f.size() ? f[cert + 12 + u32(i) * 2] : 0;
        if (!ch) break;
        p->title += char(ch);
    }
    kernel_init(*p);
    for (u32 a = p->thunks; r32(a); a += 4) w32(a, kernel_import(r32(a) & 0x7FFFFFFF));
    return "";
}

}  // namespace duke
