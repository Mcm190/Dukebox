// Guest threads that end: by returning, and from deep inside the game's code. The host thread has to come back to
// where it started, on every system. Run it on real Windows too, not only under Wine.
#include <dukebox/runtime.h>

#include <cstdio>
#include <cstring>

#include "threads.h"

using namespace duke;

namespace {
constexpr u32 kEntry = 0x20000, kReturns = 0x20010, kEndsDeep = 0x20020;
constexpr int kRounds = 200;
int returned, ended;
u32 used_early, used_late;
const DukeHost* host;
volatile u32 poll;

// Leaves nothing useful on the host's stack, so that a wrong frame is noticed.
__attribute__((noinline)) void wipe(int byte) {
    volatile char junk[8192];
    for (volatile char& c : junk) c = char(byte);
}
__attribute__((noinline)) void deep(int n) {
    volatile char here[256];
    here[n] = char(n);
    if (n) deep(n - 1);
    else { wipe(0); end_thread(7); }
    here[0] = here[n];
}
void returns(DukeCtx*) { wipe(0); returned++; }
void ends_deep(DukeCtx*) { ended++; deep(20); }
void entry(DukeCtx*) {
    for (int i = 0; i < kRounds; i++) {
        for (const u32 f : {kReturns, kEndsDeep}) wait({create_thread(f, 0, 0, 0x10000, 0, false)->object}, false, false, ~0ull);
        sleep_until(now_ns() + 1000000);  // time for the host threads to finish
        if (i == kRounds / 4) used_early = pages_used();
    }
    used_late = pages_used();
}
}  // namespace

int main() {
    std::string error;
    if (!memory_init(&error)) { std::printf("%s\n", error.c_str()); return 1; }
    const DukeFunc functions[] = {{kEntry, entry}, {kReturns, returns}, {kEndsDeep, ends_deep}};
    DukeGame game{};
    game.abi = DUKE_ABI;
    game.id = "test";
    game.funcs = functions;
    game.func_count = 3;
    game.host = &host;
    game.poll = &poll;
    bind_game(&game);
    Program p;
    p.entry = kEntry;
    run(p);
    // The stacks of threads that are gone are used again; one that never got back would keep its own.
    const bool fine = returned == kRounds && ended == kRounds && used_late <= used_early + 0x40000;
    std::printf("threads: %d returned, %d ended deep, %u KB then %u KB: %s\n", returned, ended, used_early >> 10, used_late >> 10, fine ? "fine" : "WRONG");
    std::fflush(stdout);
    std::_Exit(fine ? 0 : 1);
}
