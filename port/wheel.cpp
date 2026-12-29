/* A steering wheel. MSA_WHEEL=auto (the first one SDL knows as a wheel) or <VID>:<PID>: to the game it is the Logitech G27 its own driver
 * expects on USB, whatever it really is, with force feedback. Without the variable nothing here does anything.
 *
 * How the game talks to a wheel (cellUsbd, the G27's report and commands) and the way of handling a wheel in SDL come from nynjardin's
 * port, https://github.com/nynjardin/motorstorm-apocalypse-recomp (port/usb_wheel.cpp, wheel_sdl.cpp, wheel_haptic.cpp and the unchanged
 * wheel_force.h, MIT, see THIRD_PARTY.md).
 *
 *   MSA_WHEEL_MAP=<map>, MSA_WHEEL_MAP_046D_C29B=<map> for one wheel (wins): <control>=<source> separated by ';', on top of the defaults.
 *       controls  steer throttle brake clutch, cross square circle triangle r1 l1 r2 l2 select start r3 l3 (r1, l1: the paddles), up right down left
 *       sources   a<axis>:<from>:<to>  raw values at rest (steer: full left) and at the end; b<button>; h<hat>:<1 up, 2 right, 4 down, 8 left>;
 *                 none; <VID>:<PID>/<source>: on another device (pedals with a plug of their own)
 *   MSA_WHEEL_FFB=0..100     the most the forces may reach, percent of what the wheel can do; 30. A direct drive wheel can hurt: the limit
 *                            holds for each force and for their sum. 0: none. MSA_WHEEL_FFB_INVERT=1: the wheel pushes the wrong way.
 *   MSA_WHEEL_LOG=1          what the game asks and what is played
 *   MSA_WHEEL=fake           a test without a wheel: MSA_WHEEL_FILE holds one line, <steer -1000..1000> <throttle 0..1000> <brake> <clutch>
 *                            [buttons, hex] [hat 0-7, 8]; "x": unplugged
 *   MSA_WHEEL_VIRTUAL=<file> a made-up SDL wheel 0EB7:0020 moved by a line of raw values: <a0> <a1> <a2> <a3> <buttons, hex> <hat>; "x"
 *
 * One thread does it all: the callbacks into the game (the console's USB thread), the wheel's reading and its motors. The game makes the
 * wheel player 1; a controller or the keyboard then helps the same player (the menus) instead of being a second one. */
#include "ppu_recomp.h"
#if (defined(__linux__) || defined(PS3_MINGW))
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include "wheel_force.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
extern "C" uint64_t ppu_guest_call(uint32_t opd, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);
/* cellPad.c: a device the pads leave alone; what port 0 says, taken over by the wheel. */
extern "C" int (*g_pad_skip)(int device_index);
extern "C" int (*g_pad_fold)(unsigned buttons, int lx, int l2, int r2);
extern "C" std::atomic<unsigned> g_race_updates;       /* race_clock.cpp: grows while a race goes on, not on pause */

namespace {

enum { STEER, THROTTLE, BRAKE, CLUTCH, BUTTON0, HAT0 = BUTTON0 + 12, CONTROLS = HAT0 + 4 };
const char* const NAMES[CONTROLS] = { "steer", "throttle", "brake", "clutch", "cross", "square", "circle", "triangle", "r1", "l1", "r2", "l2",
                                      "select", "start", "r3", "l3", "up", "right", "down", "left" };       /* the buttons as the G27 reports them */
struct Wheel { float steer = 0, pedal[3] = {}; unsigned buttons = 0, hat = 8; };      /* -1 left..1, 0..1; hat: 0 up, then by eighths, 8 released */

const char* env(const char* n) { const char* e = std::getenv(n); return e ? e : ""; }
uint32_t ms() { using namespace std::chrono; return (uint32_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count(); }
bool s_log, s_fake;
std::string s_want;
std::atomic<bool> s_in_use{false};                     /* the game reads the wheel */
std::atomic<bool> s_quit{false}, s_still{false}, s_motors{false};

/* ---- the wheel through SDL ------------------------------------------------ */

struct Device { std::string key; SDL_Joystick* joy = nullptr; std::vector<Sint16> first; std::vector<char> moved; };
struct Source { char kind = 0; int index = 0, from = -32768, to = 32767; std::string device; };
Device s_main; std::vector<Device> s_extra; Source s_map[CONTROLS];

std::string key_of(int i) { char b[16]; std::snprintf(b, sizeof b, "%04X:%04X", SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i)); return b; }
bool is_wheel(int i) { return SDL_JoystickGetDeviceType(i) == SDL_JOYSTICK_TYPE_WHEEL; }
bool wanted(int i) { return s_want == "auto" ? is_wheel(i) : key_of(i) == s_want; }
int skip_pad(int i) { return !s_fake && wanted(i); }

bool open_device(Device& d, int i)
{
    d = Device();
    if (!(d.joy = SDL_JoystickOpen(i))) { std::fprintf(stderr, "[wheel] %s cannot be opened: %s\n", key_of(i).c_str(), SDL_GetError()); return false; }
    d.key = key_of(i);
    /* An axis can read as centred until it moves once: a pedal nobody touched would be half pressed. */
    for (int a = 0; a < SDL_JoystickNumAxes(d.joy); a++) { d.first.push_back(SDL_JoystickGetAxis(d.joy, a)); d.moved.push_back(0); }
    return true;
}
/* The G27's own order of buttons, a starting point for the others. Pedals only for Logitech: a wrong guess could hold the brake down. */
std::string default_map(const std::string& key)
{
    std::string m = "steer=a0:-32768:32767;cross=b0;square=b1;circle=b2;triangle=b3;r1=b4;l1=b5;r2=b6;l2=b7;select=b8;start=b9;r3=b10;l3=b11;"
                    "up=h0:1;right=h0:2;down=h0:4;left=h0:8";
    if (key.compare(0, 5, "046D:") == 0) {
#ifdef _WIN32
        m += ";throttle=a1:32767:-32768;brake=a2:32767:-32768;clutch=a3:32767:-32768";
#else
        m += ";clutch=a1:32767:-32768;throttle=a2:32767:-32768;brake=a3:32767:-32768";       /* hid-logitech: x y z rz */
#endif
    }
    return m;
}
bool parse_source(std::string t, Source& out)
{
    Source s;
    if (const size_t k = t.find('/'); k != std::string::npos) { s.device = t.substr(0, k); for (char& c : s.device) if (c >= 'a' && c <= 'f') c = (char)(c - 32); t.erase(0, k + 1); }
    int a = 0, b = 0, c = 0;
    if (t == "none") { out = s; return true; }
    if (std::sscanf(t.c_str(), "a%d:%d:%d", &a, &b, &c) == 3 && a >= 0 && b != c) { s.kind = 'a'; s.index = a; s.from = b; s.to = c; }
    else if (std::sscanf(t.c_str(), "h%d:%d", &a, &b) == 2 && a >= 0) { s.kind = 'h'; s.index = a; s.from = b; }
    else if (std::sscanf(t.c_str(), "b%d", &a) == 1 && a >= 0) { s.kind = 'b'; s.index = a; }
    else return false;
    out = s;
    return true;
}
void parse_map(const std::string& map)
{
    for (size_t at = 0; at < map.size();) {
        size_t end = map.find(';', at); if (end == std::string::npos) end = map.size();
        const std::string item = map.substr(at, end - at); at = end + 1;
        const size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        int k = 0; while (k < CONTROLS && item.substr(0, eq) != NAMES[k]) k++;
        if (k == CONTROLS || !parse_source(item.substr(eq + 1), s_map[k])) std::fprintf(stderr, "[wheel] map: '%s' not understood\n", item.c_str());
    }
}
void choose_map()
{
    for (Source& s : s_map) s = Source();
    std::string own = "MSA_WHEEL_MAP_" + s_main.key; own[own.size() - 5] = '_';
    const char* m = env(own.c_str()); if (!*m) m = env("MSA_WHEEL_MAP");
    parse_map(default_map(s_main.key)); parse_map(m);
    std::fprintf(stderr, "[wheel] map: %s\n", *m ? m : "the default one");
    for (int k : { THROTTLE, BRAKE }) if (!s_map[k].kind) std::fprintf(stderr, "[wheel] no %s: choose it in the launcher\n", NAMES[k]);
}
float value(const Source& s, bool steer)               /* 0 at rest .. 1 */
{
    Device* d = &s_main;
    if (!s.device.empty() && s.device != s_main.key) { d = nullptr; for (Device& e : s_extra) if (e.key == s.device) d = &e; }
    const float idle = steer ? 0.5f : 0.0f;
    if (!s.kind || !d || !d->joy) return idle;
    if (s.kind == 'b') return SDL_JoystickGetButton(d->joy, s.index) ? 1.0f : 0.0f;
    if (s.kind == 'h') return SDL_JoystickGetHat(d->joy, s.index) & s.from ? 1.0f : 0.0f;
    if (s.index >= (int)d->first.size()) return idle;
    const int raw = SDL_JoystickGetAxis(d->joy, s.index);
    if (!d->moved[s.index]) {
        if (std::abs(raw - d->first[s.index]) > 600) d->moved[s.index] = 1;
        else if (!steer && std::abs(raw) < 2000) return 0.0f;
    }
    const float v = (float)(raw - s.from) / (float)(s.to - s.from);
    return v < 0 ? 0 : v > 1 ? 1 : v;
}
unsigned hat_of(unsigned m) { static const unsigned char h[16] = { 8, 0, 2, 1, 4, 8, 3, 2, 6, 7, 8, 0, 5, 6, 4, 8 }; return h[m & 15]; }   /* up right down left */

/* The made-up wheel of MSA_WHEEL_VIRTUAL. */
void move_virtual()
{
    static const std::string path = env("MSA_WHEEL_VIRTUAL");
    static SDL_JoystickID id = -1; static uint32_t next;
    if (path.empty() || (int32_t)(ms() - next) < 0) return;
    next = ms() + 10;
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return;
    char line[128] = ""; const bool got = std::fgets(line, sizeof line, f); std::fclose(f);
    int a[4] = {}; unsigned buttons = 0, hat = 0;
    if (!got) return;
    if (line[0] == 'x') {
        for (int i = 0; id >= 0 && i < SDL_NumJoysticks(); i++) if (SDL_JoystickGetDeviceInstanceID(i) == id) { SDL_JoystickDetachVirtual(i); id = -1; }
        return;
    }
    if (std::sscanf(line, "%d %d %d %d %x %u", &a[0], &a[1], &a[2], &a[3], &buttons, &hat) < 4) return;
    if (id < 0) {
        SDL_VirtualJoystickDesc d; SDL_zero(d);
        d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION; d.type = SDL_JOYSTICK_TYPE_WHEEL; d.naxes = 4; d.nbuttons = 20; d.nhats = 1;
        d.vendor_id = 0x0EB7; d.product_id = 0x0020; d.name = "Virtual test wheel";
        const int i = SDL_JoystickAttachVirtualEx(&d);
        if (i < 0) { std::fprintf(stderr, "[wheel] virtual device: %s\n", SDL_GetError()); return; }
        id = SDL_JoystickGetDeviceInstanceID(i);
    }
    if (SDL_Joystick* j = SDL_JoystickFromInstanceID(id)) {
        for (int k = 0; k < 4; k++) SDL_JoystickSetVirtualAxis(j, k, (Sint16)a[k]);
        for (int k = 0; k < 20; k++) SDL_JoystickSetVirtualButton(j, k, buttons >> k & 1);
        SDL_JoystickSetVirtualHat(j, 0, (Uint8)hat);
    }
}

/* ---- the motors ------------------------------------------------------------ */

std::mutex s_force_mu; WheelForceModel s_model;        /* written from the game's threads */
SDL_Haptic* s_haptic; unsigned s_can; float s_gate; bool s_playing;
struct Effect { int id = -1; SDL_HapticEffect last; uint32_t changed = 0, started = 0; } s_level, s_slot[4];

float strength() { static const float s = [] { const char* e = env("MSA_WHEEL_FFB"); const int n = *e ? std::atoi(e) : 30; return (float)(n < 0 ? 0 : n > 100 ? 100 : n) / 100.0f; }(); return s; }
Sint16 s16(float v) { return (Sint16)(v > 1 ? 32767 : v < -1 ? -32767 : v * 32767); }
Uint16 u16(float v) { return (Uint16)(v > 1 ? 65535 : v < 0 ? 0 : v * 65535); }
void drop(Effect& e) { if (e.id >= 0 && s_haptic) SDL_HapticDestroyEffect(s_haptic, e.id); e = Effect(); }
void all_off()
{
    if (s_haptic && s_playing) { SDL_HapticStopAll(s_haptic); for (Effect& e : s_slot) drop(e); drop(s_level); }
    s_playing = false; s_gate = 0;
}
/* Only while a race goes on in the active window: nothing in a menu, on pause, behind another window or with a game that hangs. */
const char* why_not()
{
    static unsigned last; static uint32_t moved; static bool ever;
    const unsigned v = g_race_updates.load(std::memory_order_relaxed);
    if (v != last) { last = v; moved = ms(); ever = true; }
    if (!s_in_use) return "the game does not read the wheel";
    if (!SDL_GetKeyboardFocus() && !s_fake && !*env("MSA_WHEEL_VIRTUAL")) return "the window is not active";
    return !ever || ms() - moved > 250 ? "no race, or on pause" : nullptr;
}
/* An effect lives for a second and is started again before that: with the game stopped dead the wheel lets go by itself. */
void play(Effect& e, const SDL_HapticEffect& want, uint32_t period)
{
    static int errors[3];
    const uint32_t now = ms();
    if (e.id >= 0 && e.last.type != want.type) drop(e);
    bool ok = true;
    if (e.id < 0) {
        SDL_HapticEffect first = want;
        e.id = SDL_HapticNewEffect(s_haptic, &first);
        ok = e.id >= 0 && SDL_HapticRunEffect(s_haptic, e.id, 1) == 0;
        e.last = want; e.changed = e.started = now;
    } else {
        if (std::memcmp(&e.last, &want, sizeof want) && now - e.changed >= period) {
            SDL_HapticEffect next = want; ok = SDL_HapticUpdateEffect(s_haptic, e.id, &next) == 0; e.last = want; e.changed = now;
        }
        if (now - e.started >= 400) { ok = SDL_HapticRunEffect(s_haptic, e.id, 1) == 0 && ok; e.started = now; }
    }
    s_playing = true;
    int& n = errors[want.type == SDL_HAPTIC_CONSTANT ? 0 : want.type == SDL_HAPTIC_SPRING ? 1 : 2];
    if (ok) { n = 0; return; }
    if (n < 3) std::fprintf(stderr, "[wheel] force: %s\n", SDL_GetError());
    drop(e);
    if (++n == 50) { std::fprintf(stderr, "[wheel] effect %#x does not get through: no longer tried\n", want.type); s_can &= ~(unsigned)want.type; }
}
void motors(float at, int from, int to, bool own)
{
    static uint32_t last = ms(); static const char* why = ""; static int said;
    const uint32_t now = ms(), passed = now - last; last = now;
    const char* no = own ? why_not() : "the steering is on another device";
    if (no != why) { why = no; if (said++ < 60) std::fprintf(stderr, "[wheel] forces %s%s\n", no ? "off: " : "on", no ? no : ""); }
    if (no) return all_off();
    s_gate = std::fmin(1.0f, s_gate + (float)passed / 400.0f);      /* they come back softly */
    WheelForces f;
    { std::lock_guard<std::mutex> l(s_force_mu); f = s_model.render(at, strength() * s_gate); }
    if (s_log) {
        static uint32_t next; static int lines;
        if ((int32_t)(now - next) >= 0 && lines++ < 2000) {
            next = now + 100;
            std::fprintf(stderr, "[wheel] out: at %+.3f level %+.3f", at, f.level);
            for (int i = 0; i < 4; i++) if (f.slot[i].kind) std::fprintf(stderr, " | %s %+.2f +-%.2f k %.2f %.2f max %.2f", f.slot[i].kind == WheelCondition::SPRING ? "spring" : "damper",
                                                                        f.slot[i].centre, f.slot[i].dead, f.slot[i].left, f.slot[i].right, f.slot[i].limit);
            std::fprintf(stderr, "\n");
        }
    }
    if (!s_haptic) return;
    /* From the wheel as the game sees it to the device's own axis: `from` is its full left, `to` its full right. */
    const bool mirrored = to < from; static const bool invert = *env("MSA_WHEEL_FFB_INVERT") == '1';
    const float half = (float)std::abs(to - from) / 65535.0f, middle = ((float)from + (float)to + 1) / 65535.0f;
    if (s_can & SDL_HAPTIC_CONSTANT) {
        SDL_HapticEffect e; std::memset(&e, 0, sizeof e);
        e.type = SDL_HAPTIC_CONSTANT; e.constant.direction.type = SDL_HAPTIC_STEERING_AXIS; e.constant.length = 1000;
        e.constant.level = s16(mirrored != invert ? -f.level : f.level);
        play(s_level, e, 4);
    }
    for (int i = 0; i < 4; i++) {
        const WheelCondition& c = f.slot[i];
        const unsigned type = c.kind == WheelCondition::SPRING ? SDL_HAPTIC_SPRING : c.kind == WheelCondition::DAMPER ? SDL_HAPTIC_DAMPER : 0;
        if (!type || !(s_can & type)) { drop(s_slot[i]); continue; }
        SDL_HapticEffect e; std::memset(&e, 0, sizeof e);
        e.type = (Uint16)type; e.condition.direction.type = SDL_HAPTIC_STEERING_AXIS; e.condition.length = 1000;
        e.condition.right_sat[0] = e.condition.left_sat[0] = u16(c.limit);
        const float k = type == SDL_HAPTIC_SPRING && half > 0.01f ? 1 / half : 1;       /* the same push for the same turn */
        e.condition.right_coeff[0] = s16((mirrored ? c.left : c.right) * k); e.condition.left_coeff[0] = s16((mirrored ? c.right : c.left) * k);
        if (type == SDL_HAPTIC_SPRING) { e.condition.center[0] = s16(middle + (mirrored ? -c.centre : c.centre) * half); e.condition.deadband[0] = u16(c.dead * half); }
        play(s_slot[i], e, 20);
    }
}
void motors_open()
{
    if (strength() <= 0) { std::fprintf(stderr, "[wheel] force feedback off\n"); return; }
    if (SDL_InitSubSystem(SDL_INIT_HAPTIC) < 0 || !(s_haptic = SDL_HapticOpenFromJoystick(s_main.joy))) { std::fprintf(stderr, "[wheel] no force feedback: %s\n", SDL_GetError()); return; }
    s_can = SDL_HapticQuery(s_haptic);
    s_motors = true;
    static std::once_flag once;                         /* the game ends: this thread still runs, it stops the motors */
    std::call_once(once, [] { std::atexit([] { s_quit = true; for (int i = 0; i < 100 && s_motors && !s_still; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }); });
    std::fprintf(stderr, "[wheel] force feedback at %d %%: level %s, spring %s, damper %s\n", (int)(strength() * 100 + 0.5f),
                 s_can & SDL_HAPTIC_CONSTANT ? "yes" : "NO", s_can & SDL_HAPTIC_SPRING ? "yes" : "NO", s_can & SDL_HAPTIC_DAMPER ? "yes" : "NO");
}
void motors_close() { if (s_haptic) { all_off(); SDL_HapticClose(s_haptic); s_haptic = nullptr; } s_motors = false; }

/* ---- the wheel now --------------------------------------------------------- */

struct { std::mutex mu; unsigned buttons = 0, hat = 0; float steer = 0, brake = 0, throttle = 0; } s_pad;       /* what helps it */
int fold(unsigned b, int lx, int l2, int r2)            /* CELL_PAD_CTRL_* of port 0 */
{
    if (!s_in_use) return 0;
    static const struct { unsigned pad, wheel; } map[] = { { 0x4000, 1 }, { 0x8000, 2 }, { 0x2000, 4 }, { 0x1000, 8 }, { 0x0800, 0x10 }, { 0x0400, 0x20 },
                                                           { 0x0001, 0x100 }, { 0x0008, 0x200 }, { 0x0004, 0x400 }, { 0x0002, 0x800 } };
    unsigned w = 0; for (const auto& m : map) if (b & m.pad) w |= m.wheel;
    std::lock_guard<std::mutex> l(s_pad.mu);
    s_pad.buttons = w; s_pad.hat = b >> 4 & 15;
    s_pad.steer = std::abs(lx - 128) < 12 ? 0.0f : (float)(lx - 128) / (lx < 128 ? 128.0f : 127.0f);
    s_pad.brake = (float)l2 / 255.0f; s_pad.throttle = (float)r2 / 255.0f;
    return 1;
}
bool read_fake(Wheel& w)
{
    static const std::string path = env("MSA_WHEEL_FILE");
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return true;
    char line[96] = ""; int s, t = 0, b = 0, c = 0; bool plugged = true;
    if (std::fgets(line, sizeof line, f)) {
        if (std::sscanf(line, "%d %d %d %d %x %u", &s, &t, &b, &c, &w.buttons, &w.hat) >= 1) { w.steer = s / 1000.0f; w.pedal[0] = t / 1000.0f; w.pedal[1] = b / 1000.0f; w.pedal[2] = c / 1000.0f; }
        else plugged = line[0] != 'x';
    }
    std::fclose(f);
    return plugged;
}
bool read_sdl(Wheel& w)
{
    static uint32_t scan;
    move_virtual();
    SDL_JoystickUpdate();
    for (size_t i = s_extra.size(); i-- > 0;) if (!SDL_JoystickGetAttached(s_extra[i].joy)) { SDL_JoystickClose(s_extra[i].joy); s_extra.erase(s_extra.begin() + (long)i); }
    if (s_main.joy && !SDL_JoystickGetAttached(s_main.joy)) { std::fprintf(stderr, "[wheel] %s unplugged\n", s_main.key.c_str()); motors_close(); SDL_JoystickClose(s_main.joy); s_main = Device(); }
    if ((int32_t)(ms() - scan) >= 0) {
        scan = ms() + 1000;
        SDL_LockJoysticks();
        for (int i = 0; i < SDL_NumJoysticks(); i++) {
            const std::string key = key_of(i);
            if (!s_main.joy && wanted(i) && open_device(s_main, i)) {
                const char* n = SDL_JoystickName(s_main.joy);
                std::fprintf(stderr, "[wheel] %s %s: %d axes, %d buttons, %d hats\n", key.c_str(), n ? n : "?", SDL_JoystickNumAxes(s_main.joy), SDL_JoystickNumButtons(s_main.joy), SDL_JoystickNumHats(s_main.joy));
                choose_map(); motors_open();
            }
            bool need = false, have = key == s_main.key;
            for (const Source& s : s_map) need |= s.device == key;
            for (const Device& e : s_extra) have |= e.key == key;
            if (Device d; s_main.joy && need && !have && open_device(d, i)) { std::fprintf(stderr, "[wheel] and %s\n", key.c_str()); s_extra.push_back(d); }
        }
        SDL_UnlockJoysticks();
    }
    if (!s_main.joy) return false;
    w = Wheel();
    w.steer = value(s_map[STEER], true) * 2.0f - 1.0f;
    for (int k = 0; k < 3; k++) { const float v = (value(s_map[THROTTLE + k], false) - 0.03f) / 0.94f; w.pedal[k] = v < 0 ? 0 : v > 1 ? 1 : v; }     /* a pedal never quite reaches its ends */
    for (int k = BUTTON0; k < HAT0; k++) if (value(s_map[k], false) > 0.5f) w.buttons |= 1u << (k - BUTTON0);
    unsigned m = 0; for (int k = HAT0; k < CONTROLS; k++) if (value(s_map[k], false) > 0.5f) m |= 1u << (k - HAT0);
    w.hat = hat_of(m);
    return true;
}

/* ---- the USB bus with a G27 on it ------------------------------------------ */

constexpr uint32_t DEVICE = 1, PIPE_CONTROL = 1, PIPE_IN = 2, PIPE_OUT = 3, STALL = 4, NO_ANSWER = 5;
constexpr uint32_t DESC_EA = 0x0F8E0000u;               /* guest memory below the main stack nothing else uses (ppu_sysprx.cpp, gcm_guest_alloc) */
/* device, configuration, interface, HID, interrupt IN 0x81, interrupt OUT 0x01 */
const uint8_t DESC[] = { 0x12, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x6D, 0x04, 0x9B, 0xC2, 0x38, 0x12, 0x01, 0x02, 0x00, 0x01,
                         0x09, 0x02, 0x29, 0x00, 0x01, 0x01, 0x04, 0x80, 0x31, 0x09, 0x04, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00,
                         0x09, 0x21, 0x11, 0x01, 0x21, 0x01, 0x22, 0x85, 0x00, 0x07, 0x05, 0x81, 0x03, 0x10, 0x00, 0x02, 0x07, 0x05, 0x01, 0x03, 0x10, 0x00, 0x02 };
struct Driver { uint32_t ops, vendor, first, last; };
struct Done { uint32_t callback, result, count, arg; };
std::mutex s_mu; std::condition_variable s_wake;        /* what follows */
std::vector<Driver> s_drivers; std::deque<Done> s_done;
struct { uint32_t buffer, length, callback, arg; } s_read; bool s_reading; uint32_t s_private;
uint32_t s_ops;                                         /* of the driver that took the wheel; this thread's alone */

uint32_t arg(const ppu_context* c, int n) { return (uint32_t)c->gpr[3 + n]; }
void ret(ppu_context* c, uint32_t v) { c->gpr[3] = (uint64_t)(int64_t)(int32_t)v; }
int32_t ask(uint32_t opd) { return (int32_t)ppu_guest_call(opd, DEVICE, 0, 0, 0, 0, 0, 0, 0); }

bool plug_in(const std::vector<Driver>& all)
{
    for (const Driver& d : all) {
        if (d.vendor != 0x046D || 0xC29B < d.first || 0xC29B > d.last) continue;
        const int32_t probe = ask(vm_read32(d.ops + 4));
        if (probe) { std::fprintf(stderr, "[wheel] the game's driver says no: %d\n", probe); continue; }
        s_ops = d.ops;
        const int32_t a = ask(vm_read32(d.ops + 8));
        std::fprintf(stderr, "[wheel] taken by the game's driver: %d\n", a);
        if (!a) return true;
        s_ops = 0;
    }
    return false;
}
void unplug()
{
    uint32_t cb = 0, a = 0;
    { std::lock_guard<std::mutex> l(s_mu); if (s_reading) { cb = s_read.callback; a = s_read.arg; } s_reading = false; }
    s_in_use = false;
    { std::lock_guard<std::mutex> l(s_force_mu); s_model.reset(); }
    if (cb) ppu_guest_call(cb, NO_ANSWER, 0, a, 0, 0, 0, 0, 0);
    if (s_ops) ask(vm_read32(s_ops + 12));
    s_ops = 0;
    std::fprintf(stderr, "[wheel] taken from the game's driver\n");
}
/* The G27's report as the game's driver takes it apart (0x007EC1B8). A pedal at rest reads 0xFF. */
void report(Wheel w, uint8_t r[11])
{
    {
        std::lock_guard<std::mutex> l(s_pad.mu);
        w.buttons |= s_pad.buttons; if (s_pad.hat) w.hat = hat_of(s_pad.hat);
        if (s_pad.steer != 0) w.steer = s_pad.steer;
        w.pedal[0] = std::fmax(w.pedal[0], s_pad.throttle); w.pedal[1] = std::fmax(w.pedal[1], s_pad.brake);
    }
    int s = 0x2000 + (int)(w.steer * 0x1FFF); s = s < 0 ? 0 : s > 0x3FFF ? 0x3FFF : s;
    std::memset(r, 0, 11);
    r[0] = (uint8_t)((w.hat > 8 ? 8 : w.hat) | (w.buttons & 15) << 4); r[1] = (uint8_t)(w.buttons >> 4);
    r[3] = (uint8_t)((s & 63) << 2); r[4] = (uint8_t)(s >> 6);
    for (int k = 0; k < 3; k++) { const int v = 255 - (int)(w.pedal[k] * 255 + 0.5f); r[5 + k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
    r[8] = r[9] = 0x80;                                 /* the gear lever at rest */
}
void usb_main()
{
#ifdef __linux__
    pthread_setname_np(pthread_self(), "wheel");
#endif
    if (!s_fake) {
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (SDL_InitSubSystem(SDL_INIT_JOYSTICK) < 0) { std::fprintf(stderr, "[wheel] SDL: %s\n", SDL_GetError()); return; }
    }
    bool plugged = false; size_t tried = 0; uint32_t last = 0; Wheel w;
    for (;;) {
        std::vector<Driver> drivers;
        { std::unique_lock<std::mutex> l(s_mu); if (s_done.empty()) s_wake.wait_for(l, std::chrono::milliseconds(4)); drivers = s_drivers; }
        if (s_quit) { all_off(); s_still = true; return; }
        const bool here = s_fake ? read_fake(w) : read_sdl(w);
        if (!here) { if (plugged) unplug(); plugged = false; tried = 0; }
        else if (!plugged && drivers.size() > tried) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));        /* the driver may not be through with registering */
            plugged = plug_in(drivers); tried = drivers.size();
        }
        if (here) motors(w.steer, s_fake ? -32768 : s_map[STEER].from, s_fake ? 32767 : s_map[STEER].to, s_fake || (s_map[STEER].kind == 'a' && (s_map[STEER].device.empty() || s_map[STEER].device == s_main.key)));
        for (;;) {
            Done d;
            { std::lock_guard<std::mutex> l(s_mu); if (s_done.empty()) break; d = s_done.front(); s_done.pop_front(); }
            if (d.callback) ppu_guest_call(d.callback, d.result, d.count, d.arg, 0, 0, 0, 0, 0);
        }
        if (!plugged || ms() - last < 4) continue;
        decltype(s_read) r;
        { std::lock_guard<std::mutex> l(s_mu); if (!s_reading) continue; r = s_read; s_reading = false; }
        last = ms();
        uint8_t b[11]; report(w, b);
        const uint32_t n = r.length < sizeof b ? r.length : (uint32_t)sizeof b;
        for (uint32_t i = 0; i < n; i++) vm_write8(r.buffer + i, b[i]);
        if (!s_in_use.exchange(true)) std::fprintf(stderr, "[wheel] the game reads the wheel (%u bytes)\n", r.length);
        ppu_guest_call(r.callback, 0, n, r.arg, 0, 0, 0, 0, 0);
    }
}
void finish(const Done& d) { { std::lock_guard<std::mutex> l(s_mu); s_done.push_back(d); } s_wake.notify_one(); }

/* ---- cellUsbd as the game calls it ----------------------------------------- */

void usbd_init(ppu_context* c) { for (uint32_t i = 0; i < sizeof DESC; i++) vm_write8(DESC_EA + i, DESC[i]); ret(c, 0); }
void usbd_register(ppu_context* c)                      /* (ops: name, probe, attach, detach; vendor, first product, last product) */
{
    std::fprintf(stderr, "[wheel] the game's driver: vendor %04X, products %04X-%04X\n", arg(c, 1), arg(c, 2), arg(c, 3));
    { std::lock_guard<std::mutex> l(s_mu); s_drivers.push_back({ arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3) }); }
    static std::once_flag once; std::call_once(once, [] { std::thread(usb_main).detach(); });
    ret(c, 0);
}
void usbd_unregister(ppu_context* c) { std::lock_guard<std::mutex> l(s_mu); s_drivers.clear(); s_reading = false; s_done.clear(); ret(c, 0); }
void usbd_scan(ppu_context* c)                          /* (device, after this descriptor or 0, type) -> descriptor or 0 */
{
    uint32_t at = 0;
    if (const uint32_t from = arg(c, 1)) { at = from - DESC_EA; if (at >= sizeof DESC) return ret(c, 0); at += DESC[at]; }
    for (; at < sizeof DESC; at += DESC[at]) if (DESC[at + 1] == (uint8_t)arg(c, 2)) return ret(c, DESC_EA + at);
    ret(c, 0);
}
void usbd_open(ppu_context* c) { const uint32_t e = arg(c, 1); ret(c, !e ? PIPE_CONTROL : vm_read8(e + 2) & 0x80 ? PIPE_IN : PIPE_OUT); }
void usbd_close(ppu_context* c) { if (arg(c, 0) == PIPE_IN) { std::lock_guard<std::mutex> l(s_mu); s_reading = false; } ret(c, 0); }
void usbd_control(ppu_context* c)                       /* (pipe, request, buffer, callback, its argument) */
{
    const uint32_t q = arg(c, 1); const unsigned type = vm_read8(q), request = vm_read8(q + 1);
    const bool known = type == 0 && request == 9;       /* SET_CONFIGURATION */
    if (s_log) std::fprintf(stderr, "[wheel] control %02X/%02X value %04X%s\n", type, request, vm_read16(q + 2), known ? "" : ": refused");
    finish({ arg(c, 3), known ? 0 : STALL, 0, arg(c, 4) });
    ret(c, 0);
}
void usbd_interrupt(ppu_context* c)                     /* (pipe, buffer, length, callback, its argument) */
{
    const uint32_t buffer = arg(c, 1), length = arg(c, 2);
    if (arg(c, 0) == PIPE_IN) { std::lock_guard<std::mutex> l(s_mu); s_read = { buffer, length, arg(c, 3), arg(c, 4) }; s_reading = true; }
    else if (arg(c, 0) == PIPE_OUT) {
        uint8_t b[16] = {}; const uint32_t n = length < sizeof b ? length : (uint32_t)sizeof b;
        for (uint32_t i = 0; i < n; i++) b[i] = vm_read8(buffer + i);
        bool unknown = false;
        { std::lock_guard<std::mutex> l(s_force_mu); s_model.command(b, n, &unknown); }
        static std::atomic<int> said{0}, lines{0};
        if (unknown && said++ < 10) std::fprintf(stderr, "[wheel] a force of kind %02X is not played\n", b[1]);
        if (s_log && lines++ < 300) std::fprintf(stderr, "[wheel] force %02X %02X %02X %02X %02X %02X %02X\n", b[0], b[1], b[2], b[3], b[4], b[5], b[6]);
        finish({ arg(c, 3), 0, length, arg(c, 4) });
    } else return ret(c, 0x80110003u);
    ret(c, 0);
}
void usbd_set_private(ppu_context* c) { s_private = arg(c, 1); ret(c, 0); }
void usbd_get_private(ppu_context* c) { ret(c, s_private); }
void usbd_location(ppu_context* c) { for (int i = 0; i < 7; i++) vm_write8(arg(c, 1) + i, i == 0); ret(c, 0); }    /* port 1, no hub */

} // namespace

void msa_wheel_register()
{
    s_want = env("MSA_WHEEL");
    for (char& ch : s_want) if (ch >= 'a' && ch <= 'f' && s_want.find(':') != std::string::npos) ch = (char)(ch - 32);
    if (s_want.empty() || s_want == "0" || s_want == "off") return;
    s_fake = s_want == "fake"; s_log = *env("MSA_WHEEL_LOG") == '1';
    if (!s_fake) g_pad_skip = skip_pad;
    g_pad_fold = fold;
    ps3_hle_register_ctx(0xD0E766FEu, "cellUsbdInit", usbd_init);
    ps3_hle_register_ctx(0xBD554BCBu, "cellUsbdRegisterExtraLdd2", usbd_register);
    ps3_hle_register_ctx(0x90460081u, "cellUsbdUnregisterExtraLdd", usbd_unregister);
    ps3_hle_register_ctx(0x2FB08E1Eu, "cellUsbdScanStaticDescriptor", usbd_scan);
    ps3_hle_register_ctx(0x254289ACu, "cellUsbdOpenPipe", usbd_open);
    ps3_hle_register_ctx(0x9763E962u, "cellUsbdClosePipe", usbd_close);
    ps3_hle_register_ctx(0x97CF128Eu, "cellUsbdControlTransfer", usbd_control);
    ps3_hle_register_ctx(0x0F411262u, "cellUsbdInterruptTransfer", usbd_interrupt);
    ps3_hle_register_ctx(0x63BFDB97u, "cellUsbdSetPrivateData", usbd_set_private);
    ps3_hle_register_ctx(0x5DE3AF36u, "cellUsbdGetPrivateData", usbd_get_private);
    ps3_hle_register_ctx(0xDB819E03u, "cellUsbdGetDeviceLocation", usbd_location);
    std::fprintf(stderr, "[wheel] MSA_WHEEL=%s: the game is told of a Logitech G27\n", s_want.c_str());
}

/* `--wheel-watch`, for the launcher: what the wheels and pedals say until stdin closes. Tab-separated lines:
 *   dev <VID:PID> <1: a wheel> <axes> <buttons> <hats> <default map> <name>;  gone <VID:PID>;  st <VID:PID> <axis,axis..> <pressed button,..> <hat,..>
 *   push <VID:PID> <what went wrong, or nothing>: the answer to a line "push <VID:PID> <percent> <1: inverted>" on stdin, a short push to the left */
int msa_wheel_watch()
{
    static std::mutex mu; static std::string pushed; static int percent, inverted;
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) < 0) return 1;
    std::thread([] {
        char b[64], key[16]; int p, i;
        while (std::fgets(b, sizeof b, stdin)) if (std::sscanf(b, "push %15s %d %d", key, &p, &i) == 3) { std::lock_guard<std::mutex> l(mu); pushed = key; percent = p; inverted = i; }
        std::_Exit(0);
    }).detach();
    struct Seen { Device d; std::string last; SDL_Haptic* h = nullptr; int effect = -1; };
    std::vector<Seen> open;
    for (;;) {
        SDL_Event ev; while (SDL_PollEvent(&ev)) {}
        move_virtual(); SDL_JoystickUpdate();
        for (size_t i = open.size(); i-- > 0;) if (!SDL_JoystickGetAttached(open[i].d.joy)) {
            std::printf("gone\t%s\n", open[i].d.key.c_str());
            if (open[i].h) SDL_HapticClose(open[i].h);
            SDL_JoystickClose(open[i].d.joy); open.erase(open.begin() + (long)i);
        }
        for (int i = 0; i < SDL_NumJoysticks(); i++) {
            const std::string key = key_of(i); bool known = !is_wheel(i) && SDL_IsGameController(i);     /* wheels, and what is no controller: pedals, a base SDL does not know */
            for (const Seen& s : open) known |= s.d.key == key;
            Seen s;
            if (known || !open_device(s.d, i)) continue;
            const char* n = SDL_JoystickName(s.d.joy);
            std::printf("dev\t%s\t%d\t%d\t%d\t%d\t%s\t%s\n", key.c_str(), is_wheel(i), SDL_JoystickNumAxes(s.d.joy), SDL_JoystickNumButtons(s.d.joy), SDL_JoystickNumHats(s.d.joy), default_map(key).c_str(), n ? n : "?");
            open.push_back(s);
        }
        std::string key; int p = 0, inv = 0;
        { std::lock_guard<std::mutex> l(mu); std::swap(key, pushed); p = percent; inv = inverted; }
        for (Seen& s : open) {
            if (s.d.key == key) {
                const char* wrong = nullptr;
                if (SDL_InitSubSystem(SDL_INIT_HAPTIC) < 0 || (!s.h && !(s.h = SDL_HapticOpenFromJoystick(s.d.joy)))) wrong = SDL_GetError();
                else {
                    if (s.effect >= 0) SDL_HapticDestroyEffect(s.h, s.effect);
                    SDL_HapticEffect e; std::memset(&e, 0, sizeof e);
                    e.type = SDL_HAPTIC_CONSTANT; e.constant.direction.type = SDL_HAPTIC_STEERING_AXIS; e.constant.length = 500; e.constant.attack_length = e.constant.fade_length = 200;
                    e.constant.level = s16((inv ? -1.0f : 1.0f) * (float)(p < 0 ? 0 : p > 40 ? 40 : p) / 100.0f);        /* a test stays mild */
                    if ((s.effect = SDL_HapticNewEffect(s.h, &e)) < 0 || SDL_HapticRunEffect(s.h, s.effect, 1) < 0) wrong = SDL_GetError();
                }
                std::printf("push\t%s\t%s\n", key.c_str(), wrong ? wrong : "");
            }
            std::string t = "st\t" + s.d.key + "\t", sep;
            for (int a = 0; a < SDL_JoystickNumAxes(s.d.joy); a++) { t += (a ? "," : "") + std::to_string(SDL_JoystickGetAxis(s.d.joy, a)); }
            t += '\t';
            for (int b = 0; b < SDL_JoystickNumButtons(s.d.joy); b++) if (SDL_JoystickGetButton(s.d.joy, b)) { t += sep + std::to_string(b); sep = ","; }
            t += '\t';
            for (int h = 0; h < SDL_JoystickNumHats(s.d.joy); h++) t += (h ? "," : "") + std::to_string(SDL_JoystickGetHat(s.d.joy, h));
            if (t != s.last) { s.last = t; std::printf("%s\n", t.c_str()); }
        }
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
}
#else
void msa_wheel_register() {}
int msa_wheel_watch() { return 1; }
#endif
