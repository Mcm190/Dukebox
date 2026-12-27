// The Xbox kernel's exports, by ordinal, as far as games use them.
#include "kernel.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <unordered_map>

#include "files.h"
#include "threads.h"
#include "sha1.h"

namespace duke {

ConsoleSettings console;
std::function<void(u32, u32, u32, u32)> on_display_mode;

namespace {

struct Handle {
    enum Kind { None, ThreadH, Object, FileH, Link } kind = None;
    u32 object = 0;  // guest object
    std::shared_ptr<File> file;
    std::string link;
    int refs = 1;
};
std::unordered_map<u32, Handle> handles;
u32 next_handle = 0x10;

u32 add_handle(Handle h) {
    const u32 v = next_handle;
    next_handle += 4;
    handles[v] = std::move(h);
    return v;
}
Handle* get(u32 h) {
    auto it = handles.find(h);
    return it == handles.end() ? nullptr : &it->second;
}
Handle::Kind kind_of(u32 h) { Handle* p = get(h); return p ? p->kind : Handle::None; }
u32 object_of(u32 h) {
    if (h == 0xFFFFFFFE) return current()->object;
    Handle* p = get(h);
    return p ? p->object : 0;
}

struct Args {
    DukeCtx* c;
    int fast;  // arguments in registers
    u32 operator[](int i) const { return i < fast ? c->r[i ? DUKE_EDX : DUKE_ECX] : r32(c->r[DUKE_ESP] + 4 + 4 * u32(i - fast)); }
};

u64 deadline(u32 p) {  // a LARGE_INTEGER*: negative is relative, 100 ns units
    if (!p) return ~0ull;
    const s64 t = rd<s64>(p);
    if (t <= 0) return now_ns() + u64(-t) * 100;
    const u64 now = system_time();
    return now_ns() + (u64(t) > now ? (u64(t) - now) * 100 : 0);
}

std::string ansi(u32 s) {  // ANSI_STRING*
    if (!s || !r32(s + 4)) return "";
    return std::string(reinterpret_cast<char*>(ptr(r32(s + 4))), rd<u16>(s));
}
std::string rooted(u32 root, const std::string& n) {
    if (root == 0xFFFFFFFD) return "\\??\\" + n;
    if (Handle* h = get(root); h && h->file) return h->file->path + "\\" + n;
    return n;
}
std::string object_name(u32 attributes) { return rooted(r32(attributes), ansi(r32(attributes + 4))); }
void iosb(u32 p, u32 status, u32 info) { if (p) { w32(p, status); w32(p + 4, info); } }

// What every finished read or write tells the caller.
u32 io_done(u32 event, u32 apc, u32 context, u32 iosb_at, u32 status, u32 info) {
    iosb(iosb_at, status, info);
    if (event) if (u32 o = object_of(event)) signal(o, 1);
    if (apc) current()->apcs.push_back({apc, context, iosb_at});
    return status;
}

// ---- virtual memory ----
struct Region { u32 size; std::vector<bool> committed; };
std::map<u32, Region> regions;
Region* region_at(u32 a, u32* base) {
    auto it = regions.upper_bound(a);
    if (it == regions.begin()) return nullptr;
    --it;
    if (a >= it->first + it->second.size) return nullptr;
    *base = it->first;
    return &it->second;
}
u32 allocate(u32 at_p, u32 size_p, u32 type, u32) {
    u32 at = r32(at_p), size = r32(size_p);
    if (!size) return kStatusInvalidParameter;
    u32 base = 0;
    Region* r = at ? region_at(at, &base) : nullptr;
    if (!r) {
        size = (size + 0xFFFF) & ~0xFFFFu;
        base = at ? pages_alloc(size, 0x10000, at & ~0xFFFFu, (at & ~0xFFFFu) + size - 1, false) : pages_alloc(size, 0x10000, 0x10000, kRam - 1, false);
        if (!base) return kStatusNoMemory;
        r = &(regions[base] = Region{size, std::vector<bool>(size >> 12)});
        at = base;
    } else {
        size += at & 0xFFF;
        at &= ~0xFFFu;
        size = std::min((size + 0xFFF) & ~0xFFFu, base + r->size - at);
    }
    if (type & 0x1000)
        for (u32 a = at; a < at + size; a += 0x1000) {
            const u32 i = (a - base) >> 12;
            if (!r->committed[i]) { memset(ptr(a), 0, 0x1000); r->committed[i] = true; }
        }
    w32(at_p, at);
    w32(size_p, size);
    return 0;
}
u32 release(u32 at_p, u32 size_p, u32 type) {
    const u32 at = r32(at_p) & ~0xFFFu, size = r32(size_p);
    u32 base = 0;
    Region* r = region_at(at, &base);
    if (!r) return kStatusInvalidParameter;
    if (type & 0x8000) { w32(size_p, r->size); regions.erase(base); pages_free(base); return 0; }
    const u32 n = size ? (size + 0xFFF) & ~0xFFFu : r->size - (at - base);
    for (u32 a = at; a < at + n && a < base + r->size; a += 0x1000) r->committed[(a - base) >> 12] = false;
    w32(at_p, at);
    w32(size_p, n);
    return 0;
}

// ---- time fields ----
bool leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
int month_days(int y, int mo) { static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31}; return d[mo - 1] + (mo == 2 && leap(y)); }

// ---- exports ----
struct Export { const char* name; int args; int fast; u32 (*fn)(Args&); };
#define E(ord, name, n, ...) {ord, {name, n, 0, [](Args& a) -> u32 { (void)a; __VA_ARGS__ }}}
#define F(ord, name, n, ...) {ord, {name, n, n < 2 ? n : 2, [](Args& a) -> u32 { (void)a; __VA_ARGS__ }}}

u32 lock_enter(u32 s) {
    Thread* t = current();
    if (rd<s32>(s + 0x10) == -1 || !r32(s + 0x18)) { w32(s + 0x10, 0); w32(s + 0x14, 1); w32(s + 0x18, t->object); return 0; }
    w32(s + 0x10, r32(s + 0x10) + 1);
    if (r32(s + 0x18) == t->object) { w32(s + 0x14, r32(s + 0x14) + 1); return 0; }
    wait({s}, false, false, ~0ull);  // the leaving thread hands ownership over
    w32(s + 0x14, 1);
    w32(s + 0x18, t->object);
    return 0;
}
u32 lock_leave(u32 s) {
    const u32 n = r32(s + 0x14) - 1;
    w32(s + 0x14, n);
    const s32 waiting = rd<s32>(s + 0x10) - 1;
    w32(s + 0x10, u32(waiting));
    if (n) return 0;
    w32(s + 0x18, 0);
    if (waiting >= 0) { w32(s + 0x18, 1); signal(s, 1); reschedule(); }
    return 0;
}

const std::unordered_map<u32, Export> exports = {
    E(1, "AvGetSavedDataAddress", 0, return 0;),
    E(2, "AvSendTVEncoderOption", 4, {
        // 6: QUERY_AV_CAPABILITIES. Pack, NTSC-M, 60 Hz, and the user's progressive and widescreen flags.
        if (a[3]) w32(a[3], a[1] == 6 ? u32(console.av_pack) | 0x00000100 | 0x00400000 | (console.widescreen ? 0x00010000 : 0) : 0);
        return 0;
    }),
    E(3, "AvSetDisplayMode", 6, if (on_display_mode) on_display_mode(a[2], a[3], a[4], a[5]); return 0;),
    E(4, "AvSetSavedDataAddress", 1, return 0;),
    E(8, "DbgPrint", 0, log("game: %s", reinterpret_cast<char*>(ptr(a[0]))); return 0;),
    E(14, "ExAllocatePool", 1, return pool_alloc(a[0]);),
    E(15, "ExAllocatePoolWithTag", 2, return pool_alloc(a[0]);),
    E(17, "ExFreePool", 1, pool_free(a[0]); return 0;),
    E(23, "ExQueryPoolBlockSize", 1, return pool_size(a[0]);),
    E(24, "ExQueryNonVolatileSetting", 5, {
        u32 v = 0;
        switch (a[0]) {
        case 0x7: v = console.language; break;
        case 0x8: v = console.widescreen ? 0x00010000 : 0; break;
        case 0x9: v = console.surround ? 0x00010002 : 0; break;  // surround with Dolby Digital, or stereo
        case 0x103: v = 0x00400100; break;      // NTSC-M, 60 Hz
        case 0x104: v = console.region; break;
        default: break;
        }
        if (a[1]) w32(a[1], 4);
        const u32 n = a[3];
        if (a[2]) { memset(ptr(a[2]), 0, n); memcpy(ptr(a[2]), &v, std::min(n, 4u)); }
        if (a[4]) w32(a[4], std::min(n, 4u));
        return 0;
    }),
    E(44, "HalGetInterruptVector", 2, if (a[1]) wr<u8>(a[1], u8(26 - a[0])); return a[0] + 0x30;),
    E(46, "HalReadWritePCISpace", 6, if (!a[5] && a[3]) memset(ptr(a[3]), 0, a[4]); return 0;),
    E(47, "HalRegisterShutdownNotification", 2, return 0;),
    E(49, "HalReturnToFirmware", 1, log("the game returned to the dashboard (%u)", a[0]); stop(); return 0;),
    E(65, "IoCreateDevice", 6, return kStatusNotSupported;),
    E(67, "IoCreateSymbolicLink", 2, fs_link(ansi(a[0]), ansi(a[1])); return 0;),
    E(74, "IoInvalidDeviceRequest", 2, return kStatusNotSupported;),
    E(81, "IoStartNextPacket", 1, return 0;),
    E(83, "IoStartPacket", 3, return 0;),
    F(87, "IofCompleteRequest", 2, return 0;),
    E(95, "KeBugCheck", 1, fatal("The game reported a fault (code %08X)", a[0]);),
    E(97, "KeCancelTimer", 1, return timer_cancel(a[0]);),
    E(98, "KeConnectInterrupt", 1, {
        const u32 i = a[0];
        interrupt_connect({i, r32(i), r32(i + 4), r32(i + 8) + 0x30, r32(i + 12)});
        wr<u8>(i + 16, 1);
        return 1;
    }),
    E(99, "KeDelayExecutionThread", 3, {
        const u32 r = wait({}, false, a[1], deadline(a[2]));
        return r == kStatusTimeout ? 0 : r;
    }),
    E(100, "KeDisconnectInterrupt", 1, interrupt_disconnect(a[0]); return 1;),
    E(107, "KeInitializeDpc", 3, memset(ptr(a[0]), 0, 0x1C); wr<u16>(a[0], 0x13); w32(a[0] + 12, a[1]); w32(a[0] + 16, a[2]); return 0;),
    E(109, "KeInitializeInterrupt", 7, {
        const u32 i = a[0];
        w32(i, a[1]); w32(i + 4, a[2]); w32(i + 8, a[3] - 0x30); w32(i + 12, a[4] & 0xFF);
        wr<u8>(i + 16, 0); wr<u8>(i + 17, u8(a[6])); wr<u8>(i + 18, u8(a[5]));
        return 0;
    }),
    E(113, "KeInitializeTimerEx", 2, {
        memset(ptr(a[0]), 0, 0x28);
        wr<u8>(a[0], u8(8 + a[1]));
        wr<u8>(a[0] + 2, 10);
        return 0;
    }),
    E(119, "KeInsertQueueDpc", 3, const u32 r = dpc_queue(a[0], a[1], a[2]); if (irql() < 2) service(); else poke(); return r;),
    E(124, "KeQueryBasePriorityThread", 1, Thread* t = thread_of(a[0]); return t ? u32(t->priority - 8) : 0;),
    E(125, "KeQueryInterruptTime", 0, const u64 t = now_ns() / 100; a.c->r[DUKE_EDX] = u32(t >> 32); return u32(t);),
    E(128, "KeQuerySystemTime", 1, wr<u64>(a[0], system_time()); return 0;),
    E(129, "KeRaiseIrqlToDpcLevel", 0, return irql_set(2);),
    E(137, "KeRemoveQueueDpc", 1, return dpc_remove(a[0]);),
    E(139, "KeRestoreFloatingPointState", 1, return 0;),
    E(142, "KeSaveFloatingPointState", 1, return 0;),
    E(143, "KeSetBasePriorityThread", 2, {
        Thread* t = thread_of(a[0]);
        if (!t) return 0;
        const int old = t->priority - 8, inc = int(a[1]);
        t->priority = inc >= 16 ? 15 : inc <= -16 ? 1 : std::clamp(8 + inc, 1, 31);
        reschedule();
        return u32(old);
    }),
    E(144, "KeSetDisableBoostThread", 2, return 0;),
    E(145, "KeSetEvent", 3, const u32 old = r32(a[0] + 4); signal(a[0], 1); if (!a[2]) reschedule(); return old;),
    E(149, "KeSetTimer", 4, {
        const s64 d = s64(u64(a[2]) << 32 | a[1]);
        const bool was = timer_cancel(a[0]);
        timer_set(a[0], now_ns() + (d < 0 ? u64(-d) * 100 : 0), 0, a[3]);
        return was;
    }),
    E(150, "KeSetTimerEx", 5, {
        const s64 d = s64(u64(a[2]) << 32 | a[1]);
        const bool was = timer_cancel(a[0]);
        timer_set(a[0], now_ns() + (d < 0 ? u64(-d) * 100 : 0), a[3], a[4]);
        return was;
    }),
    E(151, "KeStallExecutionProcessor", 1, return 0;),
    E(153, "KeSynchronizeExecution", 3, {
        const u32 old = a.c->iflag;
        a.c->iflag = 0;
        const DukeCtx saved = *a.c;
        const u32 fn = a[1], ctx = a[2];
        a.c->r[DUKE_ESP] -= 64;
        const u32 r = guest_call(a.c, fn, {ctx});
        *a.c = saved;
        a.c->iflag = old;
        return r;
    }),
    E(158, "KeWaitForMultipleObjects", 8, {
        std::vector<u32> o;
        for (u32 i = 0; i < a[0]; i++) o.push_back(r32(a[1] + i * 4));
        return wait(o, a[2] == 0, a[5], deadline(a[6]));
    }),
    E(159, "KeWaitForSingleObject", 5, return wait({a[0]}, false, a[3], deadline(a[4]));),
    F(160, "KfRaiseIrql", 1, return irql_set(a[0] & 0xFF);),
    F(161, "KfLowerIrql", 1, irql_set(a[0] & 0xFF); if (!(a[0] & 0xFF)) { service(); reschedule(); } return 0;),
    E(165, "MmAllocateContiguousMemory", 1, {
        const u32 p = pages_alloc(a[0], 0, 0, kRam - 1, true);
        return p ? p | kContig : 0;
    }),
    E(166, "MmAllocateContiguousMemoryEx", 5, {
        const u32 p = pages_alloc(a[0], a[3], a[1], a[2], true);
        return p ? p | kContig : 0;
    }),
    E(167, "MmAllocateSystemMemory", 2, return pages_alloc(a[0], 0, 0, kRam - 1, false);),
    E(168, "MmClaimGpuInstanceMemory", 2, {
        static u32 at = 0;
        if (!at) at = pages_alloc(0x100000, 0x100000, 0, kRam - 1, true);
        if (a[1]) w32(a[1], 0);
        return kContig | (at + 0x100000);
    }),
    E(171, "MmFreeContiguousMemory", 1, pages_free(a[0]); return 0;),
    E(172, "MmFreeSystemMemory", 2, const u32 n = pages_size(a[0]) >> 12; pages_free(a[0]); return n;),
    E(173, "MmGetPhysicalAddress", 1, return a[0] & (kRam - 1);),
    E(175, "MmLockUnlockBufferPages", 3, return 0;),
    E(176, "MmLockUnlockPhysicalPage", 2, return 0;),
    E(178, "MmPersistContiguousMemory", 3, return 0;),
    E(179, "MmQueryAddressProtect", 1, return 4;),
    E(180, "MmQueryAllocationSize", 1, return pages_size(a[0]);),
    E(182, "MmSetAddressProtect", 3, return 0;),
    E(184, "NtAllocateVirtualMemory", 5, return allocate(a[0], a[2], a[3], a[4]);),
    E(187, "NtClose", 1, return handles.erase(a[0]) ? 0 : kStatusInvalidHandle;),
    E(190, "NtCreateFile", 9, {
        u32 info = 0;
        std::shared_ptr<File> f;
        const std::string n = object_name(a[2]);
        const u32 s = file_open(n, a[1], a[7], a[8], &f, &info);
        if (trace_kernel) log("open %s -> %08X", n.c_str(), s);
        iosb(a[3], s, info);
        if (s == 0) { Handle h; h.kind = Handle::FileH; h.file = f; w32(a[0], add_handle(h)); }
        return s;
    }),
    E(196, "NtDeviceIoControlFile", 10, {
        const u32 out = a[8], room = a[9];
        u32 n = 0;
        if (out && room) memset(ptr(out), 0, room);
        if (a[5] == 0x70000 && room >= 24) {  // disk geometry: 512-byte sectors
            wr<u64>(out, 0x4C00); w32(out + 8, 12); w32(out + 12, 16); w32(out + 16, 63); w32(out + 20, 512);
            n = 24;
        } else if (a[5] == 0x74004 && room >= 32) {  // partition: 750 MB, like the console's cache partitions
            wr<u64>(out, 0x80000); wr<u64>(out + 8, 0x2EE00000); w32(out + 20, 1);
            n = 32;
        } else if (const u32 in = a[6]; a[5] == 0x4D014 && in && a[7] >= 0x2C && rd<u8>(in + 0x1C) == 0x5A && (rd<u8>(in + 0x1E) & 0x3F) == 0x3E) {
            // A command to the drive: MODE SENSE, page 3E. Programs that only run from an original disc (allowed media 2 in
            // their header) ask this at the start and go back to the dashboard unless the drive has recognised the disc.
            // Many copies have that header changed and never ask, so test with one that has it as it was.
            const u8 page[] = {0, 0x1A, 0, 0, 0, 0, 0, 0, 0x3E, 0x12, 1, 1, 1};  // game partition, valid, authenticated
            const u32 to = r32(in + 0x14), size = r32(in + 0x0C);
            if (to) { memset(ptr(to), 0, size); memcpy(ptr(to), page, std::min<size_t>(size, sizeof page)); }
        } else log("NtDeviceIoControlFile: code %X", a[5]);
        return io_done(a[1], 0, 0, a[4], 0, n);
    }),
    E(198, "NtFlushBuffersFile", 2, if (Handle* h = get(a[0]); h && h->file) h->file->flush(); iosb(a[1], 0, 0); return 0;),
    E(199, "NtFreeVirtualMemory", 3, return release(a[0], a[1], a[2]);),
    E(200, "NtFsControlFile", 10, return io_done(a[1], 0, 0, a[4], 0, 0);),
    E(202, "NtOpenFile", 6, {
        u32 info = 0;
        std::shared_ptr<File> f;
        const std::string n = object_name(a[2]);
        const u32 s = file_open(n, a[1], 1, a[5], &f, &info);
        if (trace_kernel) log("open %s -> %08X", n.c_str(), s);
        iosb(a[3], s, info);
        if (s == 0) { Handle h; h.kind = Handle::FileH; h.file = f; w32(a[0], add_handle(h)); }
        return s;
    }),
    E(203, "NtOpenSymbolicLinkObject", 2, {
        std::string t;
        if (!fs_link_target(object_name(a[1]), &t)) return kStatusObjectNameNotFound;
        Handle h; h.kind = Handle::Link; h.link = t;
        w32(a[0], add_handle(h));
        return 0;
    }),
    E(205, "NtPulseEvent", 2, {
        const u32 o = object_of(a[0]);
        if (!o) return kStatusInvalidHandle;
        if (a[1]) w32(a[1], r32(o + 4));
        signal(o, 1);
        w32(o + 4, 0);
        reschedule();
        return 0;
    }),
    E(207, "NtQueryDirectoryFile", 10, {
        Handle* h = get(a[0]);
        if (!h || !h->file) return kStatusInvalidHandle;
        DirEntry e;
        const std::string mask = a[8] ? ansi(a[8]) : "";
        if (!h->file->next_entry(mask, a[9] & 0xFF, &e)) return io_done(a[1], a[2], a[3], a[4], kStatusNoMoreFiles, 0);
        const u32 b = a[5];
        memset(ptr(b), 0, 64);
        for (u32 i = 0; i < 4; i++) wr<u64>(b + 8 + i * 8, e.time);
        wr<u64>(b + 40, e.size);
        wr<u64>(b + 48, (e.size + 0x3FFF) & ~0x3FFFull);
        w32(b + 56, e.dir ? 0x10 : 0x80);
        w32(b + 60, u32(e.name.size()));
        const u32 room = a[6] > 64 ? a[6] - 64 : 0;
        memcpy(ptr(b + 64), e.name.data(), std::min<size_t>(room, e.name.size()));
        return io_done(a[1], a[2], a[3], a[4], 0, 64 + u32(e.name.size()));
    }),
    E(210, "NtQueryFullAttributesFile", 2, {
        DirEntry e;
        const u32 s = file_stat(object_name(a[0]), &e);
        if (s) return s;
        const u32 b = a[1];
        for (u32 i = 0; i < 4; i++) wr<u64>(b + i * 8, e.time);
        wr<u64>(b + 32, (e.size + 0x3FFF) & ~0x3FFFull);
        wr<u64>(b + 40, e.size);
        w32(b + 48, e.dir ? 0x10 : 0x80);
        w32(b + 52, 0);
        return 0;
    }),
    E(211, "NtQueryInformationFile", 5, {
        Handle* h = get(a[0]);
        if (!h || !h->file) return kStatusInvalidHandle;
        File& f = *h->file;
        const u32 b = a[2];
        memset(ptr(b), 0, a[3]);
        switch (a[4]) {
        case 4: for (u32 i = 0; i < 4; i++) wr<u64>(b + i * 8, f.time()); w32(b + 32, f.is_dir() ? 0x10 : 0x80); break;
        case 5: wr<u64>(b, (f.size() + 0x3FFF) & ~0x3FFFull); wr<u64>(b + 8, f.size()); w32(b + 16, 1); wr<u8>(b + 21, f.is_dir()); break;
        case 6: wr<u64>(b, a[0]); break;
        case 14: wr<u64>(b, f.pos); break;
        case 34:
            for (u32 i = 0; i < 4; i++) wr<u64>(b + i * 8, f.time());
            wr<u64>(b + 32, (f.size() + 0x3FFF) & ~0x3FFFull); wr<u64>(b + 40, f.size()); w32(b + 48, f.is_dir() ? 0x10 : 0x80);
            break;
        default: log("NtQueryInformationFile: class %u", a[4]); break;
        }
        iosb(a[1], 0, a[3]);
        return 0;
    }),
    E(215, "NtQuerySymbolicLinkObject", 3, {
        Handle* h = get(a[0]);
        if (!h || h->kind != Handle::Link) return kStatusInvalidHandle;
        const u32 n = u32(std::min<size_t>(h->link.size(), rd<u16>(a[1] + 2)));
        memcpy(ptr(r32(a[1] + 4)), h->link.data(), n);
        wr<u16>(a[1], u16(n));
        if (a[2]) w32(a[2], u32(h->link.size()));
        return 0;
    }),
    E(217, "NtQueryVirtualMemory", 2, {
        const u32 b = a[1], at = a[0] & ~0xFFFu;
        u32 base = 0;
        Region* r = region_at(at, &base);
        memset(ptr(b), 0, 28);
        w32(b, at);
        if (!r) { w32(b + 12, 0x1000); w32(b + 16, 0x10000); w32(b + 20, 1); return 0; }
        const u32 i0 = (at - base) >> 12;
        const bool on = r->committed[i0];
        u32 i = i0;
        while (i < r->committed.size() && r->committed[i] == on) i++;
        w32(b + 4, base); w32(b + 8, 4); w32(b + 12, (i - i0) << 12);
        w32(b + 16, on ? 0x1000 : 0x2000); w32(b + 20, on ? 4 : 0); w32(b + 24, 0x20000);
        return 0;
    }),
    E(218, "NtQueryVolumeInformationFile", 5, {
        const u32 b = a[2];
        memset(ptr(b), 0, a[3]);
        if (a[4] == 3) { wr<u64>(b, 0x4E000); wr<u64>(b + 8, 0x40000); w32(b + 16, 32); w32(b + 20, 512); }  // plenty of free space
        else if (a[4] == 1) { wr<u64>(b, 0); w32(b + 8, 0x58424F58); }
        else if (a[4] == 5) { w32(b, 0); w32(b + 4, 42); }
        iosb(a[1], 0, a[3]);
        return 0;
    }),
    E(219, "NtReadFile", 8, {
        Handle* h = get(a[0]);
        if (!h || !h->file) return kStatusInvalidHandle;
        File& f = *h->file;
        if (a[7]) f.pos = rd<u64>(a[7]);
        const size_t n = f.read(ptr(a[5]), a[6]);
        return io_done(a[1], a[2], a[3], a[4], n || !a[6] ? 0 : u32(kStatusEndOfFile), u32(n));
    }),
    E(224, "NtResumeThread", 2, {
        Thread* t = thread_of(object_of(a[0]));
        if (!t) return kStatusInvalidHandle;
        if (a[1]) w32(a[1], u32(t->suspended));
        resume_thread(t);
        return 0;
    }),
    E(225, "NtSetEvent", 2, {
        const u32 o = object_of(a[0]);
        if (!o) return kStatusInvalidHandle;
        if (a[1]) w32(a[1], r32(o + 4));
        signal(o, 1);
        reschedule();
        return 0;
    }),
    E(226, "NtSetInformationFile", 5, {
        Handle* h = get(a[0]);
        if (!h || !h->file) return kStatusInvalidHandle;
        u32 s = 0;
        switch (a[4]) {
        case 4: break;
        case 10: s = h->file->rename_to(rooted(r32(a[2] + 4), ansi(a[2] + 8))); if (trace_kernel) log("rename to %s -> %08X", ansi(a[2] + 8).c_str(), s); break;
        case 13: h->file->delete_on_close = rd<u8>(a[2]); break;
        case 14: h->file->pos = rd<u64>(a[2]); break;
        case 19: break;
        case 20: h->file->truncate(rd<u64>(a[2])); break;
        default: log("NtSetInformationFile: class %u", a[4]); break;
        }
        iosb(a[1], s, 0);
        return s;
    }),
    E(231, "NtSuspendThread", 2, {
        Thread* t = thread_of(object_of(a[0]));
        if (!t) return kStatusInvalidHandle;
        if (a[1]) w32(a[1], u32(t->suspended));
        suspend_thread(t);
        return 0;
    }),
    E(232, "NtUserIoApcDispatcher", 3, {
        // Hands a finished ReadFileEx/WriteFileEx to its completion routine.
        const u32 st = r32(a[1]), fn = a[0], ov = a[1];
        const DukeCtx saved = *a.c;
        a.c->r[DUKE_ESP] -= 64;
        guest_call(a.c, fn, {s32(st) < 0 ? 38u : 0u, s32(st) < 0 ? 0u : r32(ov + 4), ov});
        *a.c = saved;
        return 0;
    }),
    E(233, "NtWaitForSingleObject", 3, {
        const u32 o = object_of(a[0]);
        if (!o) return kind_of(a[0]) == Handle::FileH ? 0 : u32(kStatusInvalidHandle);
        return wait({o}, false, a[1], deadline(a[2]));
    }),
    E(234, "NtWaitForSingleObjectEx", 4, {
        const u32 o = object_of(a[0]);
        if (!o) return kind_of(a[0]) == Handle::FileH ? 0 : u32(kStatusInvalidHandle);
        return wait({o}, false, a[2], deadline(a[3]));
    }),
    E(236, "NtWriteFile", 8, {
        Handle* h = get(a[0]);
        if (!h || !h->file) return kStatusInvalidHandle;
        File& f = *h->file;
        if (a[7]) f.pos = rd<u64>(a[7]);
        const size_t n = f.write(ptr(a[5]), a[6]);
        return io_done(a[1], a[2], a[3], a[4], n == a[6] ? 0 : u32(kStatusAccessDenied), u32(n));
    }),
    E(238, "NtYieldExecution", 0, service(); reschedule(true); return 0;),
    E(246, "ObReferenceObjectByHandle", 3, {
        const u32 o = object_of(a[0]);
        if (a[2]) w32(a[2], o);
        return o ? 0 : u32(kStatusInvalidHandle);
    }),
    F(250, "ObfDereferenceObject", 1, return 0;),
    E(255, "PsCreateSystemThreadEx", 10, {
        Thread* t = create_thread(a[9], a[5], a[6], a[2], a[3], a[7]);
        if (a[4]) w32(a[4], t->id);
        Handle h; h.kind = Handle::ThreadH; h.object = t->object;
        w32(a[0], add_handle(h));
        if (trace_kernel) log("thread %u: start %08X argument %08X stack %X", t->id, t->start, t->arg1, a[2]);
        return 0;
    }),
    E(258, "PsTerminateSystemThread", 1, end_thread(a[0]);),
    E(269, "RtlCompareMemoryUlong", 3, {
        u32 n = 0;
        while (n + 4 <= a[1] && r32(a[0] + n) == a[2]) n += 4;
        return n;
    }),
    E(277, "RtlEnterCriticalSection", 1, return lock_enter(a[0]);),
    E(279, "RtlEqualString", 3, {
        const std::string x = ansi(a[0]), y = ansi(a[1]);
        if (x.size() != y.size()) return 0;
        for (size_t i = 0; i < x.size(); i++)
            if (a[2] ? toupper(u8(x[i])) != toupper(u8(y[i])) : x[i] != y[i]) return 0;
        return 1;
    }),
    E(289, "RtlInitAnsiString", 2, {
        const u32 n = a[1] ? u32(strlen(reinterpret_cast<char*>(ptr(a[1])))) : 0;
        wr<u16>(a[0], u16(n)); wr<u16>(a[0] + 2, u16(a[1] ? n + 1 : 0)); w32(a[0] + 4, a[1]);
        return 0;
    }),
    E(291, "RtlInitializeCriticalSection", 1, {
        memset(ptr(a[0]), 0, 0x1C);
        wr<u8>(a[0], 1); wr<u8>(a[0] + 2, 4);
        w32(a[0] + 8, a[0] + 8); w32(a[0] + 12, a[0] + 8);
        w32(a[0] + 0x10, 0xFFFFFFFF);
        return 0;
    }),
    E(294, "RtlLeaveCriticalSection", 1, return lock_leave(a[0]);),
    E(301, "RtlNtStatusToDosError", 1, {
        switch (a[0]) {
        case 0: return 0;
        case kStatusNoSuchFile: case kStatusObjectNameNotFound: return 2;
        case kStatusPathNotFound: return 3;
        case kStatusAccessDenied: return 5;
        case kStatusInvalidHandle: return 6;
        case kStatusNoMemory: return 8;
        case kStatusNoMoreFiles: return 18;
        case kStatusEndOfFile: return 38;
        case kStatusNotSupported: return 50;
        case kStatusInvalidParameter: return 87;
        case kStatusNameCollision: return 183;
        case kStatusPending: return 997;
        default: return 317;
        }
    }),
    E(302, "RtlRaiseException", 1, {
        const u32 code = r32(a[0]);
        if (code == 0x406D1388) return 0;  // naming a thread for a debugger
        fatal("The game raised exception %08X at %08X", code, r32(a[0] + 12));
    }),
    E(304, "RtlTimeFieldsToTime", 2, {
        const u32 p = a[0];
        const int y = rd<u16>(p), mo = rd<u16>(p + 2), d = rd<u16>(p + 4);
        if (y < 1601 || mo < 1 || mo > 12 || d < 1 || d > month_days(y, mo)) return 0;
        u64 days = u64(d - 1);
        for (int i = 1601; i < y; i++) days += leap(i) ? 366 : 365;
        for (int i = 1; i < mo; i++) days += u64(month_days(y, i));
        const u64 s = days * 86400 + rd<u16>(p + 6) * 3600u + rd<u16>(p + 8) * 60u + rd<u16>(p + 10);
        wr<u64>(a[1], s * 10000000 + rd<u16>(p + 12) * 10000u);
        return 1;
    }),
    E(305, "RtlTimeToTimeFields", 2, {
        const u64 t = rd<u64>(a[0]);
        u64 s = t / 10000000, days = s / 86400;
        s %= 86400;
        const u32 p = a[1];
        wr<u16>(p + 14, u16((days + 1) % 7));
        int y = 1601;
        while (days >= u64(leap(y) ? 366 : 365)) days -= u64(leap(y++) ? 366 : 365);
        int mo = 1;
        while (days >= u64(month_days(y, mo))) days -= u64(month_days(y, mo++));
        wr<u16>(p, u16(y)); wr<u16>(p + 2, u16(mo)); wr<u16>(p + 4, u16(days + 1));
        wr<u16>(p + 6, u16(s / 3600)); wr<u16>(p + 8, u16(s / 60 % 60)); wr<u16>(p + 10, u16(s % 60)); wr<u16>(p + 12, u16(t / 10000 % 1000));
        return 0;
    }),
    E(312, "RtlUnwind", 4, fatal("The game unwound its stack to handle an error");),
    E(327, "XeLoadSection", 1, w32(a[0] + 24, r32(a[0] + 24) + 1); return 0;),
    E(328, "XeUnloadSection", 1, w32(a[0] + 24, r32(a[0] + 24) - 1); return 0;),
    E(335, "DukeSHAInit", 1, sha1_init(ptr(a[0])); return 0;),
    E(336, "DukeSHAUpdate", 3, sha1_update(ptr(a[0]), ptr(a[1]), a[2]); return 0;),
    E(337, "DukeSHAFinal", 2, sha1_final(ptr(a[0]), ptr(a[1])); return 0;),
    E(358, "HalIsResetOrShutdownPending", 0, return 0;),
    E(359, "IoMarkIrpMustComplete", 1, return 0;),
    E(360, "HalInitiateShutdown", 0, stop(); return 0;),
};
#undef E
#undef F

// Exports that are data, and their contents.
std::unordered_map<u32, u32> data;

}  // namespace

void kernel_init(const Program& p) {
    auto put = [](u32 ord, u32 bytes) { return data[ord] = pool_alloc(bytes); };
    for (u32 o : {16u, 30u, 31u, 71u, 259u}) put(o, 32);  // object types: only their addresses matter
    w32(put(40, 4), 3);                                   // HalDiskCachePartitionCount
    tick_count_at = put(156, 4);
    put(164, 4);                                          // LaunchDataPage: none
    w32(put(322, 8), 0);                                  // XboxHardwareInfo: a retail console
    wr<u8>(data[322] + 4, 0xA1);
    wr<u8>(data[322] + 5, 0xB1);
    for (u32 o : {323u, 325u}) put(o, 16);                // hard disk and signature keys: this console's are zero
    put(354, 256);
    put(356, 4);                                          // HalBootSMCVideoMode
    put(357, 64);                                         // IdexChannelObject
    char dir[64];
    std::snprintf(dir, sizeof dir, "%08x", p.title_id);
    fs_link("\\??\\D:", "\\Device\\CdRom0");
    fs_link("\\??\\CdRom0:", "\\Device\\CdRom0");
}

u32 kernel_import(u32 ord) {
    if (auto it = data.find(ord); it != data.end()) return it->second;
    if (!exports.count(ord)) log("kernel export %u is missing", ord);
    return kKernelBase + ord * 4;
}

void kernel_call(DukeCtx* c, u32 ord) {
    auto it = exports.find(ord);
    if (it == exports.end()) fatal("The game needs kernel export %u, which is missing", ord);
    const Export& e = it->second;
    // The running thread's context is authoritative while it is in the kernel.
    Args a{c, e.fast};
    if (trace_kernel) log("[%u] %s(%X, %X, %X, %X) from %08X", current() ? current()->id : 0, e.name, a[0], a[1], a[2], a[3], r32(c->r[DUKE_ESP]));
    const u32 r = e.fn(a);
    c->r[DUKE_EAX] = r;
    c->r[DUKE_ESP] += 4 + 4 * u32(std::max(0, e.args - e.fast));
}

}  // namespace duke
