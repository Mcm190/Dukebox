#include "dukebox/input.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>

namespace duke::input {

Settings settings;
void (*filter)(int, Pad*) = nullptr;

const char* name(Control c) {
    static constexpr const char* names[] = {"D-pad up", "D-pad down", "D-pad left", "D-pad right", "Start", "Back", "Left stick click", "Right stick click", "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger",
                                            "Left stick left", "Left stick right", "Left stick up", "Left stick down", "Right stick left", "Right stick right", "Right stick up", "Right stick down"};
    return names[c];
}

// ---- bindings ----
static const char* const kMouse[] = {"", "left", "middle", "right", "x1", "x2"};

std::string Binding::text() const {
    switch (source) {
    case Source::Key: return "key:" + code;
    case Source::Mouse: return "mouse:" + code;
    case Source::Button: return "button:" + code;
    case Source::Axis: return "axis:" + code + (sign < 0 ? "-" : "+");
    default: return "";
    }
}
Binding Binding::parse(const std::string& t) {
    const auto c = t.find(':');
    if (c == std::string::npos || c + 1 >= t.size()) return {};
    const std::string kind = t.substr(0, c), rest = t.substr(c + 1);
    if (kind == "key") return {Source::Key, rest, 1};
    if (kind == "mouse") return {Source::Mouse, rest, 1};
    if (kind == "button") return {Source::Button, rest, 1};
    if (kind == "axis" && rest.size() > 1) return {Source::Axis, rest.substr(0, rest.size() - 1), rest.back() == '-' ? -1 : 1};
    return {};
}
Bindings Bindings::defaults() {
    Bindings b;
    auto keys = [&](Control c, const char* one, const char* two = "") { b.keyboard[c] = {Binding::parse(one), Binding::parse(two)}; };
    keys(Up, "key:Up"); keys(Down, "key:Down"); keys(Left, "key:Left"); keys(Right, "key:Right");
    keys(Start, "key:Return"); keys(Back, "key:Tab"); keys(L3, "key:Z"); keys(R3, "key:C");
    keys(A, "key:Space"); keys(B, "key:Left Shift"); keys(X, "key:E"); keys(Y, "key:Q"); keys(Black, "key:R"); keys(White, "key:F");
    keys(RT, "key:W", "mouse:left"); keys(LT, "key:S", "mouse:right");
    keys(LStickLeft, "key:A"); keys(LStickRight, "key:D"); keys(LStickUp, "key:I"); keys(LStickDown, "key:K");
    keys(RStickLeft, "key:Keypad 4"); keys(RStickRight, "key:Keypad 6"); keys(RStickUp, "key:Keypad 8"); keys(RStickDown, "key:Keypad 2");
    static constexpr const char* pad[] = {"button:dpup", "button:dpdown", "button:dpleft", "button:dpright", "button:start", "button:back", "button:leftstick", "button:rightstick", "button:a", "button:b", "button:x", "button:y",
                                          "button:rightshoulder", "button:leftshoulder", "axis:lefttrigger+", "axis:righttrigger+", "axis:leftx-", "axis:leftx+", "axis:lefty-", "axis:lefty+", "axis:rightx-", "axis:rightx+", "axis:righty-", "axis:righty+"};
    for (int i = 0; i < kControls; i++) b.gamepad[i][0] = Binding::parse(pad[i]);
    return b;
}
// One line per control: "keyboard A = key:Space, mouse:left".
std::string Bindings::to_text() const {
    std::string o;
    for (auto [device, what] : {std::pair{&keyboard, "keyboard "}, std::pair{&gamepad, "gamepad "}})
        for (int i = 0; i < kControls; i++) o += std::string(what) + name(Control(i)) + " = " + (*device)[i][0].text() + ", " + (*device)[i][1].text() + "\n";
    return o;
}
Bindings Bindings::from_text(const std::string& text) {
    Bindings b = defaults();
    auto trim = [](std::string s) { while (!s.empty() && isspace(u8(s.back()))) s.pop_back(); size_t i = 0; while (i < s.size() && isspace(u8(s[i]))) i++; return s.substr(i); };
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const size_t eq = line.find(" = ");
        if (eq == std::string::npos) continue;
        const std::string left = trim(line.substr(0, eq)), right = line.substr(eq + 3);
        const bool k = left.rfind("keyboard ", 0) == 0;
        if (!k && left.rfind("gamepad ", 0) != 0) continue;
        const size_t comma = right.rfind(", ") == std::string::npos ? right.rfind(',') : right.rfind(", ");
        for (int i = 0; i < kControls; i++)
            if (left.substr(k ? 9 : 8) == name(Control(i)))
                (k ? b.keyboard : b.gamepad)[i] = {Binding::parse(trim(right.substr(0, comma))), comma == std::string::npos ? Binding{} : Binding::parse(trim(right.substr(comma + 1)))};
    }
    return b;
}

namespace {
struct Code { Source source = Source::None; int code = 0, sign = 1; };
using Codes = std::array<std::array<Code, kSlots>, kControls>;
Codes keyboard_codes, gamepad_codes;
Codes resolve(const Bindings::Device& d) {
    Codes o;
    for (int i = 0; i < kControls; i++)
        for (int s = 0; s < kSlots; s++) {
            const Binding& b = d[i][s];
            Code c{b.source, -1, b.sign};
            if (b.source == Source::Key) c.code = SDL_GetScancodeFromName(b.code.c_str()) ?: -1;
            else if (b.source == Source::Button) c.code = SDL_GetGamepadButtonFromString(b.code.c_str());
            else if (b.source == Source::Axis) c.code = SDL_GetGamepadAxisFromString(b.code.c_str());
            else if (b.source == Source::Mouse) for (int m = 1; m < 6; m++) if (b.code == kMouse[m]) c.code = m;
            if (c.code < 0) c.source = Source::None;
            o[i][s] = c;
        }
    return o;
}
std::mutex mutex;
struct Player { SDL_Gamepad* pad = nullptr; Pad state; u16 rumble[2] = {}; u16 sent[2] = {}; u64 sent_at = 0; };
Player players[4];
bool mouse_down[8];
float mouse_x, mouse_y, wheel_x, wheel_y;  // movement since the last update, and as a stick
bool handles[4];
u32 connected_before, packet[4];
Pad last[4];

float value(const Code& c, SDL_Gamepad* g) {  // 0 to 1
    switch (c.source) {
    case Source::Key: { int n = 0; const bool* s = SDL_GetKeyboardState(&n); return c.code < n && s[c.code]; }
    case Source::Mouse: return mouse_down[c.code & 7];
    case Source::Button: return g && SDL_GetGamepadButton(g, SDL_GamepadButton(c.code));
    case Source::Axis: return g ? std::clamp(float(SDL_GetGamepadAxis(g, SDL_GamepadAxis(c.code))) / 32767 * float(c.sign), 0.0f, 1.0f) : 0;
    default: return 0;
    }
}
void stick(float x, float y, s16* ox, s16* oy) {  // a round dead zone, the rest rescaled
    const float d = std::sqrt(x * x + y * y), z = settings.deadzone;
    const float k = d <= z ? 0 : std::min(1.0f, (d - z) / (1 - z)) / d;
    *ox = s16(std::clamp(x * k, -1.0f, 1.0f) * 32767);
    *oy = s16(std::clamp(y * k, -1.0f, 1.0f) * 32767);
}
Pad read(SDL_Gamepad* g, bool keyboard) {
    float v[kControls];
    for (int i = 0; i < kControls; i++) {
        v[i] = 0;
        for (int s = 0; s < kSlots; s++) {
            v[i] = std::max(v[i], value(gamepad_codes[i][s], g));
            if (keyboard) v[i] = std::max(v[i], value(keyboard_codes[i][s], nullptr));
        }
    }
    Pad p;
    for (int i = 0; i < 8; i++) if (v[Up + i] > 0.5f) p.buttons |= u16(1 << i);
    for (int i = 0; i < 8; i++) p.analog[i] = u8(v[A + i] * 255);
    float x = v[LStickRight] - v[LStickLeft], rx = v[RStickRight] - v[RStickLeft], ry = v[RStickUp] - v[RStickDown];
    if (keyboard && settings.mouse == Settings::Steer) x += wheel_x;
    if (keyboard && settings.mouse == Settings::Look) { rx += wheel_x; ry -= wheel_y; }
    stick(x, v[LStickUp] - v[LStickDown], &p.lx, &p.ly);
    stick(rx, ry, &p.rx, &p.ry);
    return p;
}

void plug_in(SDL_JoystickID id) {  // under the lock
    for (auto& p : players) if (p.pad && SDL_GetGamepadID(p.pad) == id) return;
    for (auto& p : players) if (!p.pad) { p.pad = SDL_OpenGamepad(id); break; }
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

void set_bindings(const Bindings& b) {
    const Codes k = resolve(b.keyboard), g = resolve(b.gamepad);
    std::lock_guard l(mutex);
    keyboard_codes = k;
    gamepad_codes = g;
}
bool start(std::string*) {
    static bool set = false;
    if (!set) for (auto& c : gamepad_codes) set |= c[0].source != Source::None;
    if (!set) set_bindings(Bindings::defaults());
    const struct { const char* name; DukeFn fn; } entries[] = {{"XInitDevices", init}, {"XGetDevices", get_devices}, {"XGetDeviceChanges", get_changes}, {"XInputOpen", open}, {"XInputClose", close}, {"XInputGetState", get_state}, {"XInputSetState", set_state}};
    int n = 0;
    for (auto& e : entries) if (const u32 a = symbol(e.name)) { replace(a, e.fn); n++; }
    // Controllers that were there before: whoever read the events until now, the launcher, has had theirs.
    int pads = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&pads)) {
        std::lock_guard l(mutex);
        for (int i = 0; i < pads; i++) plug_in(ids[i]);
        SDL_free(ids);
    }
    log("input: %d functions replaced, %d controllers", n, pads);
    return true;
}
void event(const SDL_Event& e) {
    std::lock_guard l(mutex);
    if (e.type == SDL_EVENT_GAMEPAD_ADDED) {
        plug_in(e.gdevice.which);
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
    // The mouse holds an imaginary stick, which drifts back to the middle. A steering wheel does so more slowly.
    static u64 before = SDL_GetTicksNS();
    const u64 at = SDL_GetTicksNS();
    const float dt = std::min(0.1f, float(at - before) * 1e-9f), keep = std::exp(-dt / (settings.mouse == Settings::Steer ? 0.45f : 0.06f));
    before = at;
    wheel_x = std::clamp(wheel_x * keep + mouse_x * 0.004f * settings.mouse_speed, -1.0f, 1.0f);
    wheel_y = std::clamp(wheel_y * keep + mouse_y * 0.004f * settings.mouse_speed, -1.0f, 1.0f);
    mouse_x = mouse_y = 0;
    for (int i = 0; i < 4; i++) {
        Player& p = players[i];
        p.state = p.pad || i == 0 ? read(p.pad, i == 0) : Pad{};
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
