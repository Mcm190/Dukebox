// The Xbox around the translated program: memory, scheduler, kernel, files. One console per process.
#pragma once
#include <dukebox/guest.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace duke {

// ---- log ----
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log_to(const std::string& file);  // as well as to the console
// Ends the program with a message for the player; writes a guest stack trace to the log first.
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
extern std::function<void(const std::string&)> on_fatal;
extern bool trace_kernel;

std::string callers(const DukeCtx* c, u32 most);  // the guest functions being called, innermost first, as return addresses; null: of the running thread

// ---- guest memory ----
constexpr u32 kRam = 128u << 20;        // a retail console has 64 MB; the rest is headroom, as on a debug console
constexpr u32 kContig = 0x80000000u;    // the same RAM, as contiguous allocations and the GPU see it
extern u8* mem;                         // host address of guest address 0
bool memory_init(std::string* error);
inline u8* ptr(u32 a) { return mem + a; }
inline u8* phys(u32 a) { return mem + kContig + (a & (kRam - 1)); }
template <class T> inline T rd(u32 a) { T v; memcpy(&v, mem + a, sizeof v); return v; }
template <class T> inline void wr(u32 a, T v) { memcpy(mem + a, &v, sizeof v); }
inline u32 r32(u32 a) { return rd<u32>(a); }
inline void w32(u32 a, u32 v) { wr<u32>(a, v); }

// Page allocator (4 KB pages; virtual and physical addresses are the same number).
u32 pages_alloc(u32 bytes, u32 align, u32 lowest, u32 highest, bool top_down);  // physical address, 0 when full
void pages_free(u32 addr);
u32 pages_size(u32 addr);
u32 pages_used();  // bytes
u32 pool_alloc(u32 bytes);
void pool_free(u32 addr);
u32 pool_size(u32 addr);

// ---- time ----
// Nanoseconds since start on the console's clock. With `fast_clock`, waiting costs no real time.
u64 now_ns();
extern bool fast_clock;
constexpr u64 kTscHz = 733333333;

// ---- the program ----
struct Program {
    u32 entry = 0, thunks = 0, tls = 0, title_id = 0, stack = 0;
    std::string title;
};
// Places the executable in memory and binds its kernel imports.
std::string load_xbe(const std::vector<u8>& file, Program* out);
void bind_game(const DukeGame* game);
// Calls guest code from the host, on the guest stack in `c`; cdecl and stdcall alike. Returns eax.
u32 guest_call(DukeCtx* c, u32 addr, std::initializer_list<u32> args, u32 ecx = 0, u32 edx = 0);

// Replaces a guest function. The hook sees the state right after the call: [esp] is the return address.
using Hook = std::function<void(DukeCtx*)>;
void hook(u32 addr, Hook fn);
// The same without any indirection: `fn` takes the function's place in the call table.
void replace(u32 addr, DukeFn fn);
// Address of a library function or variable by name, 0 when the game has none.
u32 symbol(const char* name);
int d3d_build();
void probe(u32 addr, Hook fn);
DukeFn original(u32 addr);  // the translated function, also when hooked
// Returns from a hook: pops the return address and `args` stack arguments.
inline void ret(DukeCtx* c, u32 value, int args) { c->r[DUKE_EAX] = value; c->r[DUKE_ESP] += 4 + 4 * u32(args); }
inline u32 arg(DukeCtx* c, int i) { return r32(c->r[DUKE_ESP] + 4 + 4 * u32(i)); }

// ---- running ----
// Runs the program until it ends or `stop()` is called. Call on a thread of its own.
void run(const Program& p);
void stop();
bool stopping();
void poke();  // makes the running guest code look at interrupts and timers soon (any thread)

void sleep_until(u64 ns);  // guest thread: other guest threads run meanwhile

// ---- interrupts ----
enum Irq { kIrqUsb0 = 1, kIrqGpu = 3, kIrqApu = 5, kIrqAc97 = 6, kIrqIde = 14 };
void irq_set(int irq, bool level);  // any thread

// Something on the console's clock: called on guest time, between instructions, never re-entered.
// Returns when it wants to be called next (absolute now_ns), or ~0 for never.
void add_device(std::function<u64(u64 now)> tick);

// ---- devices ----
struct IoRange { u32 base, size; std::function<u32(u32 off, int size)> read; std::function<void(u32 off, u32 v, int size)> write; };
void map_io(IoRange r);

// ---- files ----
struct Disc {
    virtual ~Disc() = default;
    struct Entry { std::string name; u64 size = 0, offset = 0; bool dir = false; std::vector<Entry> children; };
    Entry root;
    virtual size_t read(u64 offset, void* to, size_t n) = 0;  // offsets as in Entry
    const Entry* find(const std::string& path) const;         // '\' separated, case does not matter
    bool read_file(const std::string& path, std::vector<u8>* out);
};
// An .iso (game partition only, or a full disc image) or a folder with the disc's files.
std::unique_ptr<Disc> open_disc(const std::string& path, std::string* error);
// The disc with the files in `folders`, laid out as on the disc, in place of its own; the first folder wins.
std::unique_ptr<Disc> add_mods(std::unique_ptr<Disc> base, const std::vector<std::string>& folders, std::vector<std::string>* replaced);
void set_disc(std::unique_ptr<Disc> d);
void set_hdd(const std::string& dir);  // where the console's hard disk lives on this PC
void fs_link(const std::string& name, const std::string& target);  // "\??\T:" -> "\Device\Harddisk0\..."


// ---- settings the console would have ----
struct ConsoleSettings {
    u32 language = 1;  // 1 English, 2 Japanese, 3 German, 4 French, 5 Spanish, 6 Italian
    u32 region = 1;    // 1 North America
    bool widescreen = false;
    bool surround = false;  // Dolby Digital, instead of stereo
    u32 av_pack = 4;   // 4: component, which allows progressive scan
};
extern ConsoleSettings console;
extern std::function<void(u32 mode, u32 format, u32 pitch, u32 framebuffer)> on_display_mode;

}  // namespace duke
