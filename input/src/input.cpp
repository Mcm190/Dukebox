#include "dukebox/input.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace duke::input {

Settings settings;
void (*filter)(int, Pad*) = nullptr;

Settings::Settings() {
    for (auto& k : keys) k = {0, 0};
    auto set = [&](Control c, int a, int b = 0) { keys[c] = {a, b}; };
    set(Up, SDL_SCANCODE_UP); set(Down, SDL_SCANCODE_DOWN); set(Left, SDL_SCANCODE_LEFT); set(Right, SDL_SCANCODE_RIGHT);
    set(Start, SDL_SCANCODE_RETURN); set(Back, SDL_SCANCODE_BACKSPACE); set(L3, SDL_SCANCODE_Z); set(R3, SDL_SCANCODE_C);
    set(A, SDL_SCANCODE_SPACE, 1000 + SDL_BUTTON_LEFT); set(B, SDL_SCANCODE_LSHIFT, 1000 + SDL_BUTTON_RIGHT); set(X, SDL_SCANCODE_E); set(Y, SDL_SCANCODE_Q);
    set(Black, SDL_SCANCODE_R); set(White, SDL_SCANCODE_F);
    set(RT, SDL_SCANCODE_W); set(LT, SDL_SCANCODE_S);
    set(LStickLeft, SDL_SCANCODE_A); set(LStickRight, SDL_SCANCODE_D); set(LStickUp, SDL_SCANCODE_I); set(LStickDown, SDL_SCANCODE_K);
    set(RStickLeft, SDL_SCANCODE_KP_4); set(RStickRight, SDL_SCANCODE_KP_6); set(RStickUp, SDL_SCANCODE_KP_8); set(RStickDown, SDL_SCANCODE_KP_2);
}
const char* name(Control c) {
    static constexpr const char* names[] = {"D-pad up", "D-pad down", "D-pad left", "D-pad right", "Start", "Back", "Left stick click", "Right stick click", "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger",
                                            "Left stick left", "Left stick right", "Left stick up", "Left stick down", "Right stick left", "Right stick right", "Right stick up", "Right stick down"};
    return names[c];
}

namespace {
std::mutex mutex;
struct Player { SDL_Gamepad* pad = nullptr; Pad state; u16 rumble[2] = {}; u16 sent[2] = {}; u64 sent_at = 0; };
Player players[4];
bool mouse_down[8];
float mouse_x, mouse_y, wheel_x, wheel_y;  // movement since the last update, and as a stick
bool handles[4];
u32 connected_before, packet[4];
Pad last[4];

bool held(int k) {
    if (k >= 1000) return k - 1000 < 8 && mouse_down[k - 1000];
    int n = 0;
    const bool* s = SDL_GetKeyboardState(&n);
    return k > 0 && k < n && s[k];
}
void stick(float x, float y, s16* ox, s16* oy) {  // a round dead zone, the rest rescaled
    const float d = std::sqrt(x * x + y * y), z = settings.deadzone;
    const float k = d <= z ? 0 : std::min(1.0f, (d - z) / (1 - z)) / d;
    *ox = s16(std::clamp(x * k, -1.0f, 1.0f) * 32767);
    *oy = s16(std::clamp(y * k, -1.0f, 1.0f) * 32767);
}
Pad read(SDL_Gamepad* g) {
    Pad p;
    auto b = [&](SDL_GamepadButton x) { return SDL_GetGamepadButton(g, x); };
    auto a = [&](SDL_GamepadAxis x) { return float(SDL_GetGamepadAxis(g, x)) / 32767; };
    p.buttons = u16(b(SDL_GAMEPAD_BUTTON_DPAD_UP) | b(SDL_GAMEPAD_BUTTON_DPAD_DOWN) << 1 | b(SDL_GAMEPAD_BUTTON_DPAD_LEFT) << 2 | b(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) << 3 | b(SDL_GAMEPAD_BUTTON_START) << 4 |
                    b(SDL_GAMEPAD_BUTTON_BACK) << 5 | b(SDL_GAMEPAD_BUTTON_LEFT_STICK) << 6 | b(SDL_GAMEPAD_BUTTON_RIGHT_STICK) << 7);
    const bool d[6] = {b(SDL_GAMEPAD_BUTTON_SOUTH), b(SDL_GAMEPAD_BUTTON_EAST), b(SDL_GAMEPAD_BUTTON_WEST), b(SDL_GAMEPAD_BUTTON_NORTH), b(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER), b(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)};
    for (int i = 0; i < 6; i++) p.analog[i] = d[i] ? 255 : 0;
    p.analog[6] = u8(std::clamp(a(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0.0f, 1.0f) * 255);
    p.analog[7] = u8(std::clamp(a(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0.0f, 1.0f) * 255);
    stick(a(SDL_GAMEPAD_AXIS_LEFTX), -a(SDL_GAMEPAD_AXIS_LEFTY), &p.lx, &p.ly);
    stick(a(SDL_GAMEPAD_AXIS_RIGHTX), -a(SDL_GAMEPAD_AXIS_RIGHTY), &p.rx, &p.ry);
    return p;
}
void add_keys(Pad* p) {
    auto on = [&](Control c) { return held(settings.keys[c][0]) || held(settings.keys[c][1]); };
    for (int i = 0; i < 8; i++) if (on(Control(Up + i))) p->buttons |= u16(1 << i);
    for (int i = 0; i < 8; i++) if (on(Control(A + i))) p->analog[i] = 255;
    auto axis = [&](Control lo, Control hi, s16* v) { const int d = on(hi) - on(lo); if (d) *v = s16(d * 32767); };
    axis(LStickLeft, LStickRight, &p->lx); axis(LStickDown, LStickUp, &p->ly);
    axis(RStickLeft, RStickRight, &p->rx); axis(RStickDown, RStickUp, &p->ry);
    if (settings.mouse > 0 && (std::abs(wheel_x) > 0.02f || std::abs(wheel_y) > 0.02f)) {
        p->rx = s16(std::clamp(wheel_x, -1.0f, 1.0f) * 32767);
        p->ry = s16(std::clamp(-wheel_y, -1.0f, 1.0f) * 32767);
    }
}

#define FN(name) void name(DukeCtx* c)
bool is_gamepad(u32 type) { const u32 t = symbol("XDEVICE_TYPE_GAMEPAD"); return !t || t == type; }
u32 connected() {
    std::lock_guard l(mutex);
    u32 m = 1;  // the keyboard is always there
    for (int i = 0; i < 4; i++) if (players[i].pad) m |= 1u << i;
    return m;
}
FN(get_changes) {  // type, insertions, removals
    u32 now = is_gamepad(arg(c, 0)) ? connected() : 0;
    u32 in = 0, out = 0;
    if (is_gamepad(arg(c, 0))) { in = now & ~connected_before; out = connected_before & ~now; connected_before = now; }
    w32(arg(c, 1), in);
    w32(arg(c, 2), out);
    ret(c, (in | out) != 0, 3);
}
FN(get_devices) { u32 now = is_gamepad(arg(c, 0)) ? connected() : 0; if (now) connected_before = now; ret(c, now, 1); }
FN(open) {
    const u32 port = arg(c, 1);
    const bool ok = is_gamepad(arg(c, 0)) && port < 4 && connected() >> port & 1;
    if (ok) handles[port] = true;
    ret(c, ok ? 0xDB000000u + port + 1 : 0, 4);
}
FN(close) { ret(c, 0, 1); }
FN(get_state) {
    const u32 port = arg(c, 0) - 0xDB000001u, to = arg(c, 1);
    if (port >= 4 || !(connected() >> port & 1)) return ret(c, 1167, 2);  // ERROR_DEVICE_NOT_CONNECTED
    Pad p = settings.blocked ? Pad{} : pad(int(port));
    if (filter) filter(int(port), &p);
    if (memcmp(&p, &last[port], sizeof p)) { last[port] = p; packet[port]++; }
    w32(to, packet[port]);
    wr<u16>(to + 4, p.buttons);
    memcpy(ptr(to + 6), p.analog, 8);
    const s16 s[4] = {p.lx, p.ly, p.rx, p.ry};
    memcpy(ptr(to + 14), s, 8);
    ret(c, 0, 2);
}
FN(set_state) {
    const u32 port = arg(c, 0) - 0xDB000001u, f = arg(c, 1);
    if (port < 4) { std::lock_guard l(mutex); players[port].rumble[0] = rd<u16>(f + 66); players[port].rumble[1] = rd<u16>(f + 68); }
    w32(f, 0);
    ret(c, port < 4 ? 0 : 1167, 2);
}
FN(init) { ret(c, 0, 2); }
}  // namespace

bool start(std::string*) {
    const struct { const char* name; DukeFn fn; } entries[] = {{"XInitDevices", init}, {"XGetDevices", get_devices}, {"XGetDeviceChanges", get_changes}, {"XInputOpen", open}, {"XInputClose", close}, {"XInputGetState", get_state}, {"XInputSetState", set_state}};
    int n = 0;
    for (auto& e : entries) if (const u32 a = symbol(e.name)) { replace(a, e.fn); n++; }
    log("input: %d functions replaced", n);
    return true;
}
void event(const SDL_Event& e) {
    std::lock_guard l(mutex);
    if (e.type == SDL_EVENT_GAMEPAD_ADDED) {
        for (auto& p : players) if (p.pad && SDL_GetGamepadID(p.pad) == e.gdevice.which) return;
        for (auto& p : players) if (!p.pad) { p.pad = SDL_OpenGamepad(e.gdevice.which); break; }
    } else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) {
        for (auto& p : players) if (p.pad && SDL_GetGamepadID(p.pad) == e.gdevice.which) { SDL_CloseGamepad(p.pad); p.pad = nullptr; }
    } else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        if (e.button.button < 8) mouse_down[e.button.button] = e.button.down;
    } else if (e.type == SDL_EVENT_MOUSE_MOTION) {
        mouse_x += e.motion.xrel;
        mouse_y += e.motion.yrel;
    } else if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) memset(mouse_down, 0, sizeof mouse_down);
}
void update() {
    std::lock_guard l(mutex);
    wheel_x = wheel_x * 0.7f + mouse_x * 0.01f * settings.mouse;
    wheel_y = wheel_y * 0.7f + mouse_y * 0.01f * settings.mouse;
    mouse_x = mouse_y = 0;
    for (int i = 0; i < 4; i++) {
        Player& p = players[i];
        p.state = p.pad ? read(p.pad) : Pad{};
        if (i == 0) add_keys(&p.state);
        if (!p.pad) continue;
        const float k = settings.blocked ? 0 : settings.rumble.load();
        const u16 want[2] = {u16(p.rumble[0] * k), u16(p.rumble[1] * k)};
        const u64 now = SDL_GetTicks();
        if (memcmp(want, p.sent, sizeof want) || ((want[0] | want[1]) && now - p.sent_at > 500)) {
            SDL_RumbleGamepad(p.pad, want[0], want[1], 1000);
            memcpy(p.sent, want, sizeof want);
            p.sent_at = now;
        }
    }
}
Pad pad(int i) { std::lock_guard l(mutex); return players[i].state; }
bool chord(Control a, Control b) {
    std::lock_guard l(mutex);
    auto on = [](const Pad& p, Control c) { return c < A ? p.buttons >> c & 1 : c <= RT ? p.analog[c - A] > 100 : false; };
    for (auto& p : players) if (on(p.state, a) && on(p.state, b)) return true;
    return false;
}

}  // namespace duke::input
