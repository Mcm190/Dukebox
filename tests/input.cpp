// Controllers reach the game whether they were plugged in before it started, with a launcher that has read SDL's events
// about them, or while it runs.
#include <SDL3/SDL.h>
#include <dukebox/input.h>
#include <dukebox/runtime.h>

#include <cstdio>
#include <cstdlib>

using namespace duke;

namespace {
SDL_JoystickID plug_in(const char* name) {
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.name = name;
    return SDL_AttachVirtualJoystick(&d);
}
void read_events(bool game) {
    for (SDL_Event e; SDL_PollEvent(&e);) if (game) input::event(e);
}
bool reaches(SDL_JoystickID id) {  // as whichever player: real controllers may be plugged in too
    SDL_Joystick* j = SDL_OpenJoystick(id);
    bool fine = j != nullptr;
    for (const bool down : {true, false}) {
        SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_START, down);
        read_events(true);
        input::update();
        bool pressed = false;
        for (int i = 0; i < 4; i++) pressed |= input::pad(i).buttons >> input::Start & 1;
        fine &= pressed == down;
    }
    SDL_CloseJoystick(j);
    return fine;
}
}  // namespace

int main(int, char**) {
    if (!SDL_Init(SDL_INIT_GAMEPAD)) { std::printf("%s\n", SDL_GetError()); return 1; }
    const DukeHost* host;
    volatile u32 poll;
    const DukeFunc functions[] = {{0x20000, [](DukeCtx*) {}}};
    DukeGame game{};
    game.abi = DUKE_ABI;
    game.id = "test";
    game.funcs = functions;
    game.func_count = 1;
    game.host = &host;
    game.poll = &poll;
    std::string error;
    if (!memory_init(&error)) { std::printf("%s\n", error.c_str()); return 1; }
    bind_game(&game);

    const SDL_JoystickID before = plug_in("before");
    SDL_OpenGamepad(before);
    read_events(false);  // the launcher
    if (!input::start(&error)) { std::printf("%s\n", error.c_str()); return 1; }
    const bool one = reaches(before);
    const SDL_JoystickID later = plug_in("later");
    read_events(true);
    const bool two = reaches(later), still = reaches(before);
    std::printf("input: plugged in before %s, later %s, both %s\n", one ? "fine" : "WRONG", two ? "fine" : "WRONG", still ? "fine" : "WRONG");
    std::fflush(stdout);
    std::_Exit(one && two && still ? 0 : 1);
}
