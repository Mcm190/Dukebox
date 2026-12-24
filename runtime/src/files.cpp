// The console's file systems: the game disc (read-only, straight from the image) and the hard disk (a folder).
#include "files.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>

#include "threads.h"

#ifdef _WIN32
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#else
#define fseek64 fseeko
#define ftell64 ftello
#endif

namespace duke {
namespace fs = std::filesystem;

static fs::path u8p(const std::string& s) { return fs::path(reinterpret_cast<const char8_t*>(s.c_str())); }
static std::string p8(const fs::path& p) { auto s = p.u8string(); return std::string(s.begin(), s.end()); }
static std::FILE* open_host(const fs::path& p, const char* mode) {
#ifdef _WIN32
    return _wfopen(p.c_str(), std::wstring(mode, mode + strlen(mode)).c_str());
#else
    return std::fopen(p.c_str(), mode);
#endif
}
static bool same(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return tolower(u8(x)) == tolower(u8(y)); });
}
static std::string lower(std::string s) {
    for (char& c : s) c = char(tolower(u8(c)));
    return s;
}
static std::vector<std::string> split(const std::string& p) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : p) {
        if (c == '\\' || c == '/') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// ---- disc images ----
const Disc::Entry* Disc::find(const std::string& path) const {
    const Entry* e = &root;
    for (auto& part : split(path)) {
        auto it = std::find_if(e->children.begin(), e->children.end(), [&](auto& c) { return same(c.name, part); });
        if (it == e->children.end()) return nullptr;
        e = &*it;
    }
    return e;
}
bool Disc::read_file(const std::string& path, std::vector<u8>* out) {
    const Entry* e = find(path);
    if (!e || e->dir) return false;
    out->resize(size_t(e->size));
    return read(e->offset, out->data(), out->size()) == out->size();
}

namespace {

struct IsoDisc : Disc {
    std::FILE* f = nullptr;
    std::mutex lock;
    u64 base = 0;  // where the game partition starts
    ~IsoDisc() override { if (f) std::fclose(f); }
    size_t read(u64 off, void* to, size_t n) override {
        std::lock_guard l(lock);
        if (fseek64(f, s64(base + off), SEEK_SET) != 0) return 0;
        return std::fread(to, 1, n, f);
    }
    bool walk(u32 sector, u32 size, Entry* into, int depth) {
        if (!size) return true;
        if (size > (4u << 20) || depth > 16) return false;
        std::vector<u8> d(size);
        if (read(u64(sector) * 2048, d.data(), size) != size) return false;
        std::vector<u32> todo{0};
        std::vector<bool> seen(size / 4 + 1);
        while (!todo.empty()) {
            const u32 o = todo.back();
            todo.pop_back();
            if (o + 14 > size || seen[o / 4]) continue;
            seen[o / 4] = true;
            auto r16 = [&](u32 at) { return u32(d[at] | d[at + 1] << 8); };
            auto r32_ = [&](u32 at) { return r16(at) | r16(at + 2) << 16; };
            const u32 left = r16(o), right = r16(o + 2);
            if (left == 0xFFFF) continue;
            const u32 n = d[o + 13];
            if (o + 14 + n > size) continue;
            Entry e;
            e.name.assign(reinterpret_cast<char*>(&d[o + 14]), n);
            e.dir = d[o + 12] & 0x10;
            e.size = r32_(o + 8);
            e.offset = u64(r32_(o + 4)) * 2048;
            if (left) todo.push_back(left * 4);
            if (right) todo.push_back(right * 4);
            if (e.dir) { const u32 bytes = u32(e.size); e.size = 0; if (!walk(r32_(o + 4), bytes, &e, depth + 1)) return false; }
            into->children.push_back(std::move(e));
        }
        std::sort(into->children.begin(), into->children.end(), [](auto& a, auto& b) { return lower(a.name) < lower(b.name); });
        return true;
    }
};

struct FolderDisc : Disc {
    std::vector<fs::path> files;
    std::mutex lock;
    std::map<u32, std::FILE*> open;
    ~FolderDisc() override { for (auto& [i, f] : open) std::fclose(f); }
    void walk(const fs::path& p, Entry* into) {
        std::error_code ec;
        for (auto& x : fs::directory_iterator(p, ec)) {
            Entry e;
            e.name = p8(x.path().filename());
            e.dir = x.is_directory(ec);
            if (e.dir) walk(x.path(), &e);
            else { e.size = x.file_size(ec); e.offset = u64(files.size()) << 40; files.push_back(x.path()); }
            into->children.push_back(std::move(e));
        }
        std::sort(into->children.begin(), into->children.end(), [](auto& a, auto& b) { return lower(a.name) < lower(b.name); });
    }
    size_t read(u64 off, void* to, size_t n) override {
        std::lock_guard l(lock);
        const u32 i = u32(off >> 40);
        if (i >= files.size()) return 0;
        std::FILE*& f = open[i];
        if (!f) f = open_host(files[i], "rb");
        if (!f || fseek64(f, s64(off & ((1ull << 40) - 1)), SEEK_SET) != 0) return 0;
        return std::fread(to, 1, n, f);
    }
};

// A disc with files of the player's in place of some of its own.
struct ModDisc : Disc {
    static constexpr u64 kMod = 1ull << 63;
    std::unique_ptr<Disc> base;
    FolderDisc mods;
    size_t read(u64 off, void* to, size_t n) override { return off & kMod ? mods.read(off & ~kMod, to, n) : base->read(off, to, n); }
    static void lay(const Entry& from, Entry* into, std::vector<std::string>* done, const std::string& at) {
        for (const Entry& e : from.children) {
            auto it = std::find_if(into->children.begin(), into->children.end(), [&](auto& c) { return same(c.name, e.name); });
            if (e.dir) {
                if (it != into->children.end() && !it->dir) continue;
                if (it == into->children.end()) { into->children.push_back({e.name, 0, 0, true, {}}); it = into->children.end() - 1; }
                lay(e, &*it, done, at + e.name + "/");
                continue;
            }
            if (it != into->children.end() && it->dir) continue;
            if (it == into->children.end()) { into->children.push_back({e.name}); it = into->children.end() - 1; }
            it->size = e.size;
            it->offset = e.offset | kMod;
            done->push_back(at + e.name);
        }
    }
};

}  // namespace

std::unique_ptr<Disc> add_mods(std::unique_ptr<Disc> base, const std::vector<std::string>& folders, std::vector<std::string>* replaced) {
    auto d = std::make_unique<ModDisc>();
    d->root = base->root;
    d->base = std::move(base);
    for (auto f = folders.rbegin(); f != folders.rend(); ++f) {  // the first one is laid last, so it wins
        Disc::Entry top;
        d->mods.walk(u8p(*f), &top);
        ModDisc::lay(top, &d->root, replaced, "");
    }
    return d;
}

std::unique_ptr<Disc> open_disc(const std::string& path, std::string* error) {
    std::error_code ec;
    const fs::path p = u8p(path);
    if (fs::is_directory(p, ec)) {
        auto d = std::make_unique<FolderDisc>();
        d->root.dir = true;
        d->walk(p, &d->root);
        if (!d->find("default.xbe")) { *error = "There is no default.xbe in that folder."; return nullptr; }
        return d;
    }
    auto d = std::make_unique<IsoDisc>();
    d->root.dir = true;
    d->f = open_host(p, "rb");
    if (!d->f) { *error = "That file can't be opened."; return nullptr; }
    // The game partition alone, or behind the DVD-Video part of a full image.
    for (u64 base : {0ull, 0x18300000ull, 0xFD90000ull, 0x2080000ull, 0x89D80000ull}) {
        d->base = base;
        u8 h[28];
        if (d->read(0x10000, h, sizeof h) != sizeof h || memcmp(h, "MICROSOFT*XBOX*MEDIA", 20) != 0) continue;
        u32 sector, size;
        memcpy(&sector, h + 20, 4);
        memcpy(&size, h + 24, 4);
        if (d->walk(sector, size, &d->root, 0)) return d;
        *error = "That disc image is damaged.";
        return nullptr;
    }
    *error = "That is not an Xbox disc image.";
    return nullptr;
}

// ---- names ----
static std::unique_ptr<Disc> disc;
static fs::path hdd;
static std::map<std::string, std::string> links;
static std::mutex link_lock;

void set_disc(std::unique_ptr<Disc> d) { disc = std::move(d); }
void set_hdd(const std::string& dir) {
    hdd = u8p(dir);
    std::error_code ec;
    fs::create_directories(hdd, ec);
}
void fs_link(const std::string& name, const std::string& target) {
    std::lock_guard l(link_lock);
    links[lower(name)] = target;
}
bool fs_link_target(const std::string& name, std::string* t) {
    std::lock_guard l(link_lock);
    auto it = links.find(lower(name));
    if (it == links.end()) return false;
    *t = it->second;
    return true;
}

struct Place { enum { None, OnDisc, OnHdd, Device } where = None; std::string rest; };
static Place resolve(std::string n) {
    for (int i = 0; i < 8; i++) {
        const std::string low = lower(n);
        std::lock_guard l(link_lock);
        size_t best = 0;
        std::string to;
        for (auto& [from, t] : links)
            if (low.compare(0, from.size(), from) == 0 && (low.size() == from.size() || low[from.size()] == '\\') && from.size() > best) { best = from.size(); to = t; }
        if (!best) break;
        const std::string rest = n.substr(best);
        if (!to.empty() && to.back() == '\\' && !rest.empty() && rest[0] == '\\') to.pop_back();
        n = to + rest;
    }
    const std::string low = lower(n);
    if (low.rfind("\\device\\cdrom0", 0) == 0) return {n.size() <= 14 ? Place::Device : Place::OnDisc, n.size() > 14 ? n.substr(14) : ""};
    if (low.rfind("\\device\\harddisk0\\", 0) == 0) {
        std::string rest = n.substr(18);
        if (rest.find('\\') == std::string::npos) return {Place::Device, rest};
        return {Place::OnHdd, rest};
    }
    return {};
}

// The host path for a console path, matching names whatever their case.
static fs::path host_path(const std::string& rest) {
    fs::path p = hdd;
    std::error_code ec;
    for (auto& part : split(rest)) {
        if (part == "." || part == ".." || part.find(':') != std::string::npos) continue;  // never leave the folder
        fs::path q = p / u8p(part);
        if (!fs::exists(q, ec)) {
            for (auto& e : fs::directory_iterator(p, ec))
                if (same(p8(e.path().filename()), part)) { q = e.path(); break; }
        }
        p = q;
    }
    return p;
}

// ---- files ----
File::~File() {
    if (f) std::fclose(f);
    std::error_code ec;
    if (delete_on_close && !host.empty()) fs::remove(host, ec);
}
u64 File::size() const {
    if (on_disc) return on_disc->size;
    if (!f) return 0;
    std::fflush(f);
    std::error_code ec;
    const auto n = fs::file_size(host, ec);
    return ec ? 0 : u64(n);
}
static u64 file_time(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec) return system_time();
    const auto age = std::chrono::duration_cast<std::chrono::nanoseconds>(fs::file_time_type::clock::now() - t).count();
    return system_time() - u64(std::max<s64>(0, s64(age))) / 100;
}
u64 File::time() const { return on_disc || host.empty() ? 126000000000000000ull : file_time(host); }
size_t File::read(void* to, size_t n) {
    size_t got = 0;
    if (device) { memset(to, 0, n); got = n; }
    else if (on_disc) {
        if (pos < on_disc->size) got = disc->read(on_disc->offset + pos, to, size_t(std::min<u64>(n, on_disc->size - pos)));
    } else if (f && fseek64(f, s64(pos), SEEK_SET) == 0) got = std::fread(to, 1, n, f);
    pos += got;
    return got;
}
size_t File::write(const void* from, size_t n) {
    if (device) { pos += n; return n; }
    if (!f || fseek64(f, s64(pos), SEEK_SET) != 0) return 0;
    const size_t put = std::fwrite(from, 1, n, f);
    std::fflush(f);
    pos += put;
    return put;
}
void File::flush() { if (f) std::fflush(f); }
void File::truncate(u64 n) {
    if (!f) return;
    std::fflush(f);
    std::error_code ec;
    fs::resize_file(host, n, ec);
}
u32 File::rename_to(const std::string& name) {
    if (host.empty()) return kStatusAccessDenied;
    fs::path to;
    if (name.find('\\') == std::string::npos) to = host.parent_path() / u8p(name);
    else { const Place p = resolve(name); if (p.where != Place::OnHdd) return kStatusObjectNameNotFound; to = host_path(p.rest); }
    if (f) { std::fclose(f); f = nullptr; }
    std::error_code ec;
    fs::rename(host, to, ec);
    if (!ec) host = to;
    if (!dir) f = open_host(host, "r+b");
    return ec ? u32(kStatusAccessDenied) : 0;
}

static bool match(const char* m, const char* s) {
    if (!*m) return !*s;
    if (*m == '*') return match(m + 1, s) || (*s && match(m, s + 1));
    return *s && (*m == '?' || tolower(u8(*m)) == tolower(u8(*s))) && match(m + 1, s + 1);
}
bool File::next_entry(const std::string& mask, bool restart, DirEntry* out) {
    if (!listed || restart) {
        listing.clear();
        next = 0;
        listed = true;
        auto want = [&](const std::string& n) { return mask.empty() || mask == "*.*" || match(mask.c_str(), n.c_str()); };
        if (on_disc) {
            for (auto& e : on_disc->children) if (want(e.name)) listing.push_back({e.name, e.size, time(), e.dir});
        } else if (!host.empty()) {
            std::error_code ec;
            for (auto& e : fs::directory_iterator(host, ec)) {
                const std::string n = p8(e.path().filename());
                if (!want(n)) continue;
                const bool d = e.is_directory(ec);
                listing.push_back({n, d ? 0 : u64(e.file_size(ec)), file_time(e.path()), d});
            }
            std::sort(listing.begin(), listing.end(), [](auto& a, auto& b) { return lower(a.name) < lower(b.name); });
        }
    }
    if (next >= listing.size()) return false;
    *out = listing[next++];
    return true;
}

// disposition: 0 supersede, 1 open, 2 create, 3 open or create, 4 overwrite, 5 overwrite or create
u32 file_open(const std::string& name, u32, u32 disposition, u32 options, std::shared_ptr<File>* out, u32* info) {
    const Place p = resolve(name);
    auto f = std::make_shared<File>();
    f->path = name;
    const bool want_dir = options & 1, want_file = options & 0x40;
    if (options & 0x1000) f->delete_on_close = true;
    if (p.where == Place::None) return kStatusObjectNameNotFound;
    if (p.where == Place::Device) { f->device = true; f->dir = true; *out = f; *info = 1; if (p.rest.empty() && disc) f->on_disc = &disc->root; return 0; }
    if (p.where == Place::OnDisc) {
        const Disc::Entry* e = disc ? disc->find(p.rest) : nullptr;
        if (!e) return disposition == 1 ? u32(kStatusObjectNameNotFound) : u32(kStatusAccessDenied);
        if (want_dir && !e->dir) return kStatusNotADirectory;
        if (want_file && e->dir) return kStatusIsADirectory;
        f->on_disc = e;
        f->dir = e->dir;
        f->delete_on_close = false;
        *out = f;
        *info = 1;
        return 0;
    }
    f->host = host_path(p.rest);
    std::error_code ec;
    const bool exists = fs::exists(f->host, ec), is_dir = fs::is_directory(f->host, ec);
    if (exists && disposition == 2) return kStatusNameCollision;
    if (!exists && (disposition == 1 || disposition == 4)) {
        if (split(p.rest).size() <= 1) { fs::create_directories(f->host, ec); f->dir = true; *out = f; *info = 1; return 0; }  // a partition's root always exists
        return fs::exists(f->host.parent_path(), ec) ? kStatusObjectNameNotFound : kStatusPathNotFound;
    }
    // As on the console, nothing makes a missing parent directory; games tell from the error that they have no save yet.
    if (!exists && split(p.rest).size() > 1 && !fs::is_directory(f->host.parent_path(), ec)) return kStatusPathNotFound;
    if (exists && want_dir && !is_dir) return kStatusNotADirectory;
    if (exists && want_file && is_dir) return kStatusIsADirectory;
    if (want_dir || is_dir) {
        if (!exists) fs::create_directories(f->host, ec);
        if (ec) return kStatusAccessDenied;
        f->dir = true;
        *info = exists ? 1 : 2;
        *out = f;
        return 0;
    }
    const bool fresh = !exists || disposition == 0 || disposition == 4 || disposition == 5;
    if (!exists) fs::create_directories(f->host.parent_path(), ec);
    f->f = open_host(f->host, fresh ? "w+b" : "r+b");
    if (!f->f && !fresh) f->f = open_host(f->host, "rb");
    if (!f->f) { f->host.clear(); return kStatusAccessDenied; }
    *info = !exists ? 2 : disposition == 0 ? 0 : fresh ? 3 : 1;
    *out = f;
    return 0;
}

u32 file_stat(const std::string& name, DirEntry* out) {
    const Place p = resolve(name);
    if (p.where == Place::Device) { out->dir = true; return 0; }
    if (p.where == Place::OnDisc) {
        const Disc::Entry* e = disc ? disc->find(p.rest) : nullptr;
        if (!e) return kStatusObjectNameNotFound;
        *out = {e->name, e->size, 126000000000000000ull, e->dir};
        return 0;
    }
    if (p.where != Place::OnHdd) return kStatusObjectNameNotFound;
    const fs::path h = host_path(p.rest);
    std::error_code ec;
    if (!fs::exists(h, ec)) return kStatusObjectNameNotFound;
    out->dir = fs::is_directory(h, ec);
    out->size = out->dir ? 0 : u64(fs::file_size(h, ec));
    out->time = file_time(h);
    out->name = p8(h.filename());
    return 0;
}

}  // namespace duke
