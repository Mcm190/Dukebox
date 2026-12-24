// dukebox-boot: runs a translated game library without a window. For bringing up a new game.
//   dukebox-boot GAME_LIBRARY DISC XBE_NAME [--trace] [--seconds N] [--fast]
#include <dlfcn.h>
#include <dukebox/runtime.h>

#include <cstdlib>
#include <thread>

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    int seconds = 10;
    for (int i = 4; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--trace") duke::trace_kernel = true;
        if (a == "--fast") duke::fast_clock = true;
        if (a == "--seconds") seconds = std::atoi(argv[++i]);
    }
    void* lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) { duke::log("%s", dlerror()); return 1; }
    auto entry = reinterpret_cast<DukeGameEntry>(dlsym(lib, "duke_game"));
    std::string e;
    if (!duke::memory_init(&e)) { duke::log("%s", e.c_str()); return 1; }
    auto disc = duke::open_disc(argv[2], &e);
    std::vector<u8> xbe;
    if (!disc || !disc->read_file(argv[3], &xbe)) { duke::log("%s", e.c_str()); return 1; }
    duke::set_disc(std::move(disc));
    duke::set_hdd("hdd");
    duke::Program p;
    if (e = duke::load_xbe(xbe, &p); !e.empty()) { duke::log("%s", e.c_str()); return 1; }
    duke::bind_game(entry());
    duke::log("%s (%08X), entry %08X", p.title.c_str(), p.title_id, p.entry);
    std::thread([=] { std::this_thread::sleep_for(std::chrono::seconds(seconds)); duke::log("time is up"); duke::fatal("stopped here"); }).detach();
    duke::run(p);
    duke::log("ended");
    std::_Exit(0);
}
