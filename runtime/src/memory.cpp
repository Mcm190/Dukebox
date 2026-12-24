#include <dukebox/runtime.h>

#include <algorithm>
#include <map>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace duke {

u8* mem = nullptr;

// The console's RAM is seen three times: at its own address, cached at 0x80000000 and write-combined at 0xF0000000.
// The first 64 KB of the low view stay unmapped, so that null pointers are caught.
bool memory_init(std::string* error) {
    constexpr u64 kSpace = 1ull << 32;
    constexpr u32 kLow = 0x10000;
#ifdef _WIN32
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kRam, nullptr);
    if (!map) { *error = "not enough memory"; return false; }
    for (int attempt = 0; attempt < 64; attempt++) {
        u8* base = static_cast<u8*>(VirtualAlloc(nullptr, kSpace + kLow, MEM_RESERVE, PAGE_NOACCESS));
        if (!base) break;
        VirtualFree(base, 0, MEM_RELEASE);
        void* a = MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, 0, kLow, kRam - kLow, base + kLow);
        void* b = MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, 0, 0, kRam, base + kContig);
        void* c = MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, 0, 0, kRam, base + 0xF0000000u);
        if (a && b && c) { mem = base; return true; }
        if (a) UnmapViewOfFile(a);
        if (b) UnmapViewOfFile(b);
        if (c) UnmapViewOfFile(c);
    }
    *error = "can't reserve the console's address space";
    return false;
#else
    const int fd = memfd_create("xbox-ram", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, kRam) != 0) { *error = "not enough memory"; return false; }
    void* p = mmap(nullptr, kSpace + kLow, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) { *error = "can't reserve the console's address space"; close(fd); return false; }
    u8* base = static_cast<u8*>(p);
    auto view = [&](u32 at, u32 from, u32 n) { return mmap(base + at, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, from) != MAP_FAILED; };
    const bool ok = view(kLow, kLow, kRam - kLow) && view(kContig, 0, kRam) && view(0xF0000000u, 0, kRam);
    close(fd);
    if (!ok) { *error = "can't map the console's memory"; return false; }
    mem = base;
    return true;
#endif
}

// ---- pages ----
static std::mutex page_lock;
static std::vector<u32> page_owner(kRam >> 12, 0);  // first page of the allocation + 1, 0 when free

u32 pages_alloc(u32 bytes, u32 align, u32 lowest, u32 highest, bool top_down) {
    std::lock_guard l(page_lock);
    const u32 n = (bytes + 0xFFF) >> 12;
    if (!n) return 0;
    align = std::max(align, 0x1000u) >> 12;
    lowest = std::max(lowest, 0x10000u) >> 12;  // the low view starts at 64 KB
    const u32 end = std::min<u64>(u64(highest) + 1, kRam) >> 12;
    auto fits = [&](u32 p, u32* skip) {
        for (u32 i = 0; i < n; i++)
            if (page_owner[p + i]) { *skip = p + i; return false; }
        return true;
    };
    u32 bad = 0;
    if (end < n || end - n < lowest) return 0;
    if (top_down) {
        for (u32 p = (end - n) / align * align; p >= lowest && p < end; p -= align) {
            if (fits(p, &bad)) { std::fill_n(&page_owner[p], n, p + 1); return p << 12; }
            if (p < align) break;
        }
    } else {
        for (u32 p = (lowest + align - 1) / align * align; p + n <= end; p += align)
            if (fits(p, &bad)) { std::fill_n(&page_owner[p], n, p + 1); return p << 12; }
    }
    static u32 last = 0;
    if (bytes != last) log("memory: no room for %u bytes", last = bytes);
    return 0;
}

u32 pages_used() {
    std::lock_guard l(page_lock);
    return u32(std::count_if(page_owner.begin(), page_owner.end(), [](u32 o) { return o != 0; })) << 12;
}

u32 pages_size(u32 addr) {
    std::lock_guard l(page_lock);
    const u32 p = (addr & (kRam - 1)) >> 12, own = page_owner[p];
    if (!own) return 0;
    u32 n = 0;
    for (u32 i = own - 1; i < page_owner.size() && page_owner[i] == own; i++) n++;
    return n << 12;
}

void pages_free(u32 addr) {
    std::lock_guard l(page_lock);
    const u32 own = page_owner[(addr & (kRam - 1)) >> 12];
    if (!own) return;
    for (u32 i = own - 1; i < page_owner.size() && page_owner[i] == own; i++) page_owner[i] = 0;
}

// ---- pool: small blocks, for kernel objects ----
static std::mutex pool_lock;
static std::map<u32, u32> pool_used, pool_free_;

u32 pool_alloc(u32 bytes) {
    std::lock_guard l(pool_lock);
    bytes = std::max(16u, (bytes + 15) & ~15u);
    for (int pass = 0; pass < 2; pass++) {
        for (auto it = pool_free_.begin(); it != pool_free_.end(); ++it) {
            if (it->second < bytes) continue;
            const u32 at = it->first, left = it->second - bytes;
            pool_free_.erase(it);
            if (left) pool_free_[at + bytes] = left;
            pool_used[at] = bytes;
            memset(ptr(at), 0, bytes);
            return at;
        }
        const u32 grow = std::max(bytes, 0x40000u);
        const u32 at = pages_alloc(grow, 0, 0, kRam - 1, false);
        if (!at) return 0;
        pool_free_[at] = (grow + 0xFFF) & ~0xFFFu;
    }
    return 0;
}

void pool_free(u32 addr) {
    std::lock_guard l(pool_lock);
    auto it = pool_used.find(addr);
    if (it == pool_used.end()) return;
    u32 at = it->first, n = it->second;
    pool_used.erase(it);
    auto next = pool_free_.lower_bound(at);
    if (next != pool_free_.end() && next->first == at + n) { n += next->second; next = pool_free_.erase(next); }
    if (next != pool_free_.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == at) { prev->second += n; return; }
    }
    pool_free_[at] = n;
}

u32 pool_size(u32 addr) {
    std::lock_guard l(pool_lock);
    auto it = pool_used.find(addr);
    return it == pool_used.end() ? 0 : it->second;
}

}  // namespace duke
