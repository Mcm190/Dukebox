// 1. finds the game's executable on the player's disc and checks it (code_hash in <id>.toml)
// 2. builder/dukebox-translate turns its code into C
// 3. builder/zig compiles that into <id>_game.so / .dll. On Windows with the commands and runtime libraries in
//    builder/winlib (tools/make_winlibs.py), which also work under Wine and Proton.
// The result goes to <data>/gamecode with a stamp naming everything it was made from, so it is rebuilt only
// when the program, the config or the kind of processor changes. The intermediate files are deleted.
#include "builder.h"

#include "paths.h"

#include <cpuid.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif


namespace fs = std::filesystem;

namespace duke::app {
namespace {

#ifdef _WIN32
constexpr const char* kExe = ".exe";
constexpr const char* kNativeTarget = "x86_64-windows-gnu";
#else
constexpr const char* kExe = "";
constexpr const char* kNativeTarget = "x86_64-linux-gnu.2.31";
#endif
// For testing the Windows program under Wine, where zig does not run: DUKEBOX_BUILD_FOR=windows makes the Linux
// program's --prepare build the .dll instead (it cannot load it, so it only checks that it linked).
const bool kForWindows = [] {
    const char* e = std::getenv("DUKEBOX_BUILD_FOR");
    return e && std::string(e) == "windows";
}();
const std::string kTarget = kForWindows ? "x86_64-windows-gnu" : kNativeTarget;
const bool kWindows = kTarget.find("windows") != std::string::npos;
constexpr int kShards = 96;

std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool write_file(const fs::path& p, const void* data, std::size_t size) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(f);
}

// The library is built for this machine: processors with AVX2 and FMA get code that uses them.
// (CPUID directly: zig's Windows libraries lack the data behind __builtin_cpu_supports.)
const char* cpu_level() {
    unsigned a = 0, b = 0, c = 0, d = 0, b7 = 0, c81 = 0;
    if (!__get_cpuid(1, &a, &b, &c, &d))
        return "x86_64_v2";
    constexpr unsigned kLeaf1 = 1u << 12 | 1u << 22 | 1u << 27 | 1u << 28 | 1u << 29;  // FMA MOVBE OSXSAVE AVX F16C
    if ((c & kLeaf1) != kLeaf1)
        return "x86_64_v2";
    unsigned xcr0 = 0, high = 0;
    __asm__("xgetbv" : "=a"(xcr0), "=d"(high) : "c"(0));
    unsigned c7 = 0;
    if ((xcr0 & 6) != 6 || !__get_cpuid_count(7, 0, &a, &b7, &c7, &d) || !__get_cpuid(0x80000001u, &a, &b, &c81, &d))
        return "x86_64_v2";
    constexpr unsigned kLeaf7 = 1u << 3 | 1u << 5 | 1u << 8;  // BMI1 AVX2 BMI2
    return (b7 & kLeaf7) == kLeaf7 && (c81 & 1u << 5) ? "x86_64_v3" : "x86_64_v2";  // LZCNT
}

// One of builder/winlib's argument lists, its {NAMES} filled in. {IN} may stand for several files.
std::vector<std::string> filled(const fs::path& file, const fs::path& builder, const std::string& out,
                                const std::vector<std::string>& in) {
    std::vector<std::string> args;
    std::ifstream f(file, std::ios::binary);
    for (std::string line; std::getline(f, line);) {
        if (line == "{IN}") {
            args.insert(args.end(), in.begin(), in.end());
            continue;
        }
        for (const auto& [name, value] : {std::pair<std::string, std::string>{"{ZIG}", str(builder / "zig")},
                                          {"{LIB}", str(builder / "winlib")}, {"{OUT}", out}})
            if (const std::size_t at = line.find(name); at != std::string::npos) line.replace(at, name.size(), value);
        args.push_back(line);
    }
    return args;
}

// Runs a program without a window, its output appended to `log`. Its exit code, -1 if it could not start.
int run(const std::vector<std::string>& args, const fs::path& log, const fs::path& zig_cache) {
#ifdef _WIN32
    std::wstring cmd;
    for (const std::string& a8 : args) {
        const std::wstring a = path_of(a8).wstring();
        if (!cmd.empty()) cmd += L' ';
        cmd += L'"';
        std::size_t slashes = 0;
        for (const wchar_t c : a) {
            if (c == L'\\') { ++slashes; continue; }
            cmd.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            slashes = 0;
            cmd += c;
        }
        cmd.append(slashes * 2, L'\\');
        cmd += L'"';
    }
    SetEnvironmentVariableW(L"ZIG_GLOBAL_CACHE_DIR", zig_cache.wstring().c_str());
    SetEnvironmentVariableW(L"ZIG_LOCAL_CACHE_DIR", zig_cache.wstring().c_str());
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out = CreateFileW(log.wstring().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = si.hStdError = out;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!ok) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(code);
#else
    std::vector<std::string> env_s;
    for (char** e = environ; *e; ++e)
        // An AppImage's own libraries are not for the compiler.
        if (std::string(*e).rfind("LD_LIBRARY_PATH=", 0) != 0 && std::string(*e).rfind("ZIG_", 0) != 0)
            env_s.emplace_back(*e);
    env_s.push_back("ZIG_GLOBAL_CACHE_DIR=" + zig_cache.string());
    env_s.push_back("ZIG_LOCAL_CACHE_DIR=" + zig_cache.string());
    std::vector<char*> envp, argv;
    for (std::string& e : env_s) envp.push_back(e.data());
    envp.push_back(nullptr);
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    pid_t pid = 0;
    const int err = posix_spawn(&pid, argv[0], &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    if (err != 0) return -1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

}  // namespace

DukeGameEntry load_game_library(const fs::path& file, std::string* error) {
#ifdef _WIN32
    const HMODULE lib = LoadLibraryW(file.wstring().c_str());
    if (!lib) { *error = "error " + std::to_string(GetLastError()); return nullptr; }
    const auto entry = reinterpret_cast<DukeGameEntry>(reinterpret_cast<void*>(GetProcAddress(lib, "duke_game")));
#else
    void* lib = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) { *error = dlerror(); return nullptr; }
    const auto entry = reinterpret_cast<DukeGameEntry>(dlsym(lib, "duke_game"));
#endif
    if (!entry || entry()->abi != DUKE_ABI) { *error = "it is of another version"; return nullptr; }
    return entry;
}

Builder::Builder(const PortInfo& port, fs::path program, fs::path data)
    : port_(port), library_name_(std::string(port.id) + (kWindows ? "_game.dll" : "_game.so")), builder_(program / "builder"),
      config_(program / (std::string(port.id) + ".toml")), work_(data / "gamecode"), log_(data / "setup.log") {
    if (const char* e = std::getenv("DUKEBOX_BUILDER_DIR"); e && *e) builder_ = path_of(e);
}

fs::path Builder::library() const { return work_ / library_name_; }

// FNV-1a over what decides the library's code: the config, the glue and headers, the program's version (which
// stands for dukebox-translate and zig, shipped with it) and the processor level.
std::string Builder::stamp() const {
    std::uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](const std::string& s) {
        for (const unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
        h ^= 0xFF; h *= 1099511628211ull;
    };
    mix(port_.version);
    mix(kTarget);
    mix(cpu_level());
    mix(std::to_string(kShards));
    mix(read_text(config_));
    mix(read_text(builder_ / "translator.id"));
    for (const char* dir : {"include", "winlib"}) {
        std::vector<fs::path> files;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(builder_ / dir, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec)) files.push_back(it->path());
        std::sort(files.begin(), files.end());
        for (const fs::path& f : files) {
            mix(str(fs::path(f.lexically_relative(builder_).generic_u8string())));
            mix(read_text(f));
        }
    }
    char buf[64];
    std::snprintf(buf, sizeof buf, "dukebox-game %016llx %s\n", static_cast<unsigned long long>(h),
                  cpu_level());
    return buf;
}

bool Builder::up_to_date() const {
    std::error_code ec;
    return fs::exists(library(), ec) && read_text(work_ / (std::string(port_.id) + "_game.stamp")) == stamp();
}

void Builder::build(const std::string& disc, BuildProgress& p) const {
    const auto start = std::chrono::steady_clock::now();
    p.error = build_steps(disc, p);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    log("game code: %s in %.1f s (%s)", p.error.empty() ? "built" : "not built", secs, str(log_).c_str());
    p.finished = true;
}

std::string Builder::build_steps(const std::string& disc_path, BuildProgress& p) const {
    std::error_code ec;
    const fs::path gen = work_ / "generated", obj = work_ / "obj", cache = work_ / "zig-cache";
    const fs::path zig = builder_ / "zig" / (std::string("zig") + kExe);
    const fs::path translate = builder_ / (std::string("dukebox-translate") + kExe);
    if (!fs::exists(translate, ec) || !fs::exists(zig, ec))
        return "Part of the program is missing (" + str(builder_) + "). Extract the whole download again.";
    fs::remove(work_ / (std::string(port_.id) + "_game.stamp"), ec);
    fs::remove(library(), ec);
    for (const fs::path& d : {gen, obj}) {
        fs::remove_all(d, ec);
        fs::create_directories(d, ec);
        if (ec) return "Cannot write to " + str(work_) + ": " + ec.message();
    }
    if (const auto space = fs::space(work_, ec); !ec && space.available < 1000ull * 1024 * 1024)
        return "Building the game needs 1 GB of free space in " + str(work_) + ".";
    fs::remove(log_, ec);

    // The player's own disc.
    p.say("Reading your disc");
    std::string err;
    const GameInfo game = load_game_info(config_);
    if (!game.error.empty()) return game.error;
    const Found disc = look_at_disc(disc_path, game);
    if (disc.kind == Found::Unreadable) return "The disc image can't be read: " + disc.why + ".";
    if (disc.kind != Found::Right) return std::string("That is a different game or release. This needs ") + port_.disc_name + ".";
    if (!write_file(work_ / "game.xbe", disc.program.data(), disc.program.size())) return "Cannot write to " + str(work_) + ".";
    p.fraction = 0.01f;

    p.say("Translating the game code to C");
    const int translated = run({str(translate), str(work_ / "game.xbe"), "--config", str(config_), "--out", str(gen), "--shards", std::to_string(kShards)}, log_, cache);
    fs::remove(work_ / "game.xbe", ec);
    if (translated != 0)
        return "Translating the game code failed.";
    p.fraction = 0.04f;

    std::vector<std::pair<std::uintmax_t, fs::path>> jobs;
    for (const auto& e : fs::directory_iterator(gen, ec))
        if (e.path().extension() == ".c") jobs.emplace_back(e.file_size(ec), e.path());
    if (jobs.size() < static_cast<std::size_t>(kShards)) return "Translating the game code produced no code.";
    std::sort(jobs.begin(), jobs.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    double total = 0.0;
    for (const auto& j : jobs) total += static_cast<double>(j.first) + 50000.0;

    p.say("Compiling the game for your PC");
    // No contraction: the game's arithmetic rounds after every step.
    std::vector<std::string> flags = {
        "-target", kTarget, std::string("-mcpu=") + cpu_level(), "-std=gnu11", "-O2", "-g0", "-w",
        "-fno-sanitize=all", "-fno-stack-protector", "-fno-strict-aliasing", "-fwrapv", "-fno-math-errno", "-ffp-contract=off",
        "-fvisibility=hidden", "-I" + str(builder_ / "include"), "-I" + str(gen)};
#ifndef _WIN32
    if (!kForWindows) flags.push_back("-fPIC");
#endif
    const bool winlib = kWindows && fs::exists(builder_ / "winlib" / "link.args", ec);
    std::atomic<std::size_t> next{0};
    std::atomic<bool> failed{false};
    std::mutex done_lock;
    double done = 0.0;
    std::vector<fs::path> objects(jobs.size());
    const unsigned n = std::clamp(std::thread::hardware_concurrency(), 1u, 32u);
    std::vector<std::thread> pool;
    std::vector<fs::path> logs;
    for (unsigned t = 0; t < n; ++t) logs.push_back(work_ / ("compile_" + std::to_string(t) + ".log"));
    for (unsigned t = 0; t < n; ++t)
        pool.emplace_back([&, t] {
            for (std::size_t i; !failed && (i = next++) < jobs.size();) {
                objects[i] = obj / (str(jobs[i].second.stem()) + ".o");
                std::vector<std::string> args = {str(zig), "cc"};
                args.insert(args.end(), flags.begin(), flags.end());
                args.insert(args.end(), {"-c", str(jobs[i].second), "-o", str(objects[i])});
                if (winlib) {
                    args = filled(builder_ / "winlib" / (std::string("compile_") + cpu_level() + ".args"), builder_,
                                  str(objects[i]), {str(jobs[i].second)});
                    args.insert(args.begin(), {str(zig), "clang"});
                    args.insert(args.end(), {"-I" + str(builder_ / "include"), "-I" + str(gen)});
                }
                if (run(args, logs[t], cache) != 0) failed = true;
                std::lock_guard<std::mutex> l(done_lock);
                done += static_cast<double>(jobs[i].first) + 50000.0;
                p.fraction = 0.04f + 0.92f * static_cast<float>(done / total);
            }
        });
    for (auto& t : pool) t.join();
    {
        std::ofstream all(log_, std::ios::app | std::ios::binary);
        for (const fs::path& l : logs) {
            all << read_text(l);
            fs::remove(l, ec);
        }
    }
    if (failed) return "Compiling the game code failed.";

    p.say("Putting it together");
    const fs::path made = work_ / ("new_" + library_name_);
    std::vector<std::string> link = {str(zig), "cc", "-target", kTarget, "-shared", "-s", "-o", str(made)};
    // One response file: a hundred paths are too long for a Windows command line.
    std::string list;
    for (const fs::path& o : objects) {
        std::u8string g = o.generic_u8string();
        list += "\"" + std::string(g.begin(), g.end()) + "\"\n";
    }
    write_file(obj / "objects.txt", list.data(), list.size());
    link.push_back("@" + str(obj / "objects.txt"));
    link.push_back("-lm");
    if (winlib) {
        link = filled(builder_ / "winlib" / "link.args", builder_, str(made), {"@" + str(obj / "objects.txt")});
        link.insert(link.begin(), {str(zig), "lld-link"});
    }
    if (run(link, log_, cache) != 0) return "Linking the game code failed.";
    for (const auto& e : fs::directory_iterator(work_, ec))  // the linker's import library, of no use here
        if (e.path().extension() == ".lib") fs::remove(e.path(), ec);
    if (kTarget == kNativeTarget && !load_game_library(made, &err)) return "The game code was built but does not load: " + err;
    fs::rename(made, library(), ec);
    if (ec) return "Cannot write " + str(library()) + ": " + ec.message();
    for (const fs::path& d : {gen, obj, cache}) fs::remove_all(d, ec);
    const std::string s = stamp();
    if (!write_file(work_ / (std::string(port_.id) + "_game.stamp"), s.data(), s.size())) return "Cannot write to " + str(work_) + ".";
    p.fraction = 1.0f;
    return {};
}

}  // namespace duke::app
