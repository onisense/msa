/* The colour of the neon wheels, for the mod "Neon Colour" (tools/make_neon_mod.py).
 *
 * The mod brings a line and a screen for the garage in the game's own menu language: three sliders, neon_hue, neon_sat
 * and neon_val, and a mark that nobody sees, neon_on, whose height on the screen tells the menu whether to show the
 * line. To go back to the game's own colour the menu moves neon_hue to the bottom of the screen; it is put back at once.
 * The game itself knows nothing of the colour: the values are taken from the sliders as they are drawn, kept in
 * dev_hdd0/neon.txt, a line for each car, and given to the renderer in place of the one constant that holds the glow.
 * The wheels of a class are one mesh, so whose wheel is being drawn is told by where it stands: in the garage there is
 * one car, in a race it is the nearest one's, and only the cars that are driven here have a colour of their own.
 * Without the mod nothing here runs, unless MSA_NEON=1 says that it is there (a race can begin before the garage was
 * seen). MSA_NEON=0: never. MSA_NEON_SET=hue,saturation,brightness: a colour for every car that has none, for tests. */
#include "ppu_recomp.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

extern "C" { extern int (*g_neon_pick)(const float at[3], float rgb[3]); extern uint32_t g_neon_draws; const char* cellGame_get_title_id(void); }

namespace {
enum : uint32_t { NAME = 0x30, LOW = 0xB8, HIGH = 0xBC, VALUE = 0xD8 };
struct Part { const char* name; float now, plain; int64_t seen; } s_part[3] = { { "neon_hue", 47, 47, 0 }, { "neon_sat", 100, 100, 0 }, { "neon_val", 100, 100, 0 } };
bool s_dirty; int64_t s_changed;
struct Car { std::string model; float v[3], rgb[3]; bool plain; };      /* model: "MINI44" */
std::mutex s_lock; std::vector<Car> s_cars;                             /* the menu writes, the renderer reads */
Car s_test, s_old; bool s_have_test, s_have_old; std::string s_car;     /* s_old: from the time of one colour for all, model is the short "MI44" */

int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
float rf(uint32_t a) { const uint32_t v = vm_read32(a); float f; memcpy(&f, &v, 4); return f; }
void wf(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); vm_write32(a, v); }
bool good(uint32_t a) { return a >= 0x10000 && a < 0x40000000 && !(a & 3); }
std::string file() { const char* d = getenv("PS3_HDD0_ROOT"); return std::string(d && *d ? d : "dev_hdd0") + "/neon.txt"; }

/* The sliders -> what the shader wants. It multiplies the glow by ten and cuts it off at one, and the halo grows with
 * what was there before the cut. So the strongest of red, green and blue gets the strength of the halo, and the others a
 * tenth of what is to be seen: the lines on the wheel then have the colour that was chosen, not a washed-out one. */
Car car(const std::string& model, const float* p)
{
    Car r{ model, { p[0], p[1], p[2] }, {}, true };
    const float h = fmodf(p[0] * 3.6f, 360.f) / 60.f, s = p[1] / 100.f, v = p[2] / 100.f;
    for (int k = 0; k < 3; k++) {
        r.plain &= fabsf(p[k] - s_part[k].plain) < .5f;
        const float n = fmodf((k == 0 ? 5.f : k == 1 ? 3.f : 1.f) + h, 6.f), c = 1.f - s * fmaxf(0.f, fminf(fminf(n, 4.f - n), 1.f));
        const float d = c <= .04045f ? c / 12.92f : powf((c + .055f) / 1.055f, 2.4f);
        r.rgb[k] = d * (.1f * fminf(1.f, 4.f * v * v) + .9f * v * v * powf(d, 6.f));
    }
    return r;
}
std::string model(uint32_t a)                                           /* "mini44" or "MINI44" at a -> "MINI44"; anything else -> "" */
{
    std::string t; if (a < 0x10000 || a >= 0x70000000) return t;
    for (uint32_t i = 0; i < 24; i++) {
        const char c = (char)vm_read8(a + i);
        if (!c) break;
        if (!isalnum((unsigned char)c)) return "";
        t += (char)toupper((unsigned char)c);
    }
    const size_t n = t.size(); if (n < 5 || n > 20 || !isdigit((unsigned char)t[n - 1]) || !isdigit((unsigned char)t[n - 2])) return "";
    for (size_t i = 0; i + 2 < n; i++) if (!isalpha((unsigned char)t[i])) return "";
    return t;
}
/* the car that stands in the garage: the game's garage holds a pointer to what it is made of */
std::string garage() { const uint32_t g = vm_read32(0x01316AE0), r = good(g) ? vm_read32(g + 0x54) : 0; return r & 3 ? "" : model(r + 0x4C); }
/* MI44 is short for MINI44, SC45 for SUPERCAR45, MC42 for MUSCLECAR42 */
bool is_short(const std::string& c, const std::string& m) { return c.size() == 4 && m.size() > 4 && c[0] == m[0] && m.find(c[1], 1) < m.size() - 2 && !m.compare(m.size() - 2, 2, c, 2, 2); }
bool find(const std::string& m, Car& out)                               /* s_lock is held */
{
    for (const Car& c : s_cars) if (c.model == m) { out = c; return true; }
    if (s_have_old && !m.empty() && (s_old.model.empty() || is_short(s_old.model, m))) { out = car(m, s_old.v); s_cars.push_back(out); s_have_old = false; s_dirty = true; return true; }
    if (s_have_test) { out = s_test; return true; }
    return false;
}
/* The racers: sixteen places, one after another, in one object that func_000D0944 makes for a race. The game's main object,
 * which 0x012ECE5C points to, has it at +0x370. (0x013219B0, used before, led to the driven car by chance, in some races only.) */
enum : uint32_t { RACER = 0x00FD9DF4, RACERS = 0x00FD9E18, STRIDE = 0x4380, AT = 0x1350, KIND = 0x221C, MODEL = 0x1C8C };
uint32_t racers()                                                       /* the first place, or 0: no race */
{
    const uint32_t o = vm_read32(0x012ECE5C), m = good(o) ? vm_read32(o + 0x370) : 0;
    return good(m) && vm_read32(m) == RACERS && vm_read32(m + 0x10) == RACER ? m + 0x10 : 0;
}
bool here(uint32_t c) { return vm_read8(c + MODEL) && (vm_read32(c + KIND) & 1); }      /* driven here, not a rival */
std::string nearest(const float* q)                                     /* "" nobody near, "-" a rival */
{
    const uint32_t first = racers(); if (!first) return "";
    uint32_t best = 0;
    float near = 12.f * 12.f;
    for (uint32_t c = first, i = 0; i < 16; i++, c += STRIDE) {
        if (!vm_read8(c + MODEL)) continue;
        float d2 = 0, along = 0;                                        /* a car is longer than it is wide: the way along it counts half */
        for (uint32_t k = 0; k < 3; k++) { const float d = q[k] - rf(c + AT + 4 * k); d2 += d * d; along += d * rf(c + AT - 0x10 + 4 * k); }
        d2 -= .75f * along * along;
        if (d2 < near) { near = d2; best = c; }
    }
    return !best ? "" : here(best) ? model(best + MODEL) : "-";
}
int pick(const float* at, float* rgb)
{
    std::string m = nearest(at); if (m == "-") return 0;
    if (m.empty()) m = garage();
    if (m.empty()) if (const uint32_t c = racers()) for (uint32_t i = 0; i < 16 && m.empty(); i++) if (here(c + i * STRIDE)) m = model(c + i * STRIDE + MODEL);   /* put back on the track: the car is there already, the picture is not */
    std::lock_guard<std::mutex> l(s_lock); Car c;
    if (!find(m, c) || c.plain) return 0;
    memcpy(rgb, c.rgb, sizeof c.rgb); return 1;
}
void keep()                                                             /* the sliders -> the car in the garage */
{
    if (s_car.empty()) return;
    const float v[3] = { s_part[0].now, s_part[1].now, s_part[2].now }; const Car n = car(s_car, v);
    std::lock_guard<std::mutex> l(s_lock);
    for (Car& c : s_cars) if (c.model == s_car) { c = n; return; }
    s_cars.push_back(n);
}
/* A line that is not shown leaves a gap in the menu: the neon's waits at the end of the list, and stands after
 * "Personalisation" (the fourth) when it is shown. The list holds pointers, each to a record that begins with its widget. */
enum : uint32_t { PLACE = 4 };
uint32_t s_menu;
bool neon_line(uint32_t rec)                                            /* its value is "Neon", in the record or pointed to by it */
{
    if (rec < 0x10000 || rec >= 0x40000000) return false;
    for (uint32_t o = 0; o < 0x40; o += 4) {
        const uint32_t p = vm_read32(rec + o);
        if (p == 0x4E656F6Eu && !vm_read8(rec + o + 4)) return true;
        if (p >= 0x10000 && p < 0x40000000 && vm_read32(p) == 0x4E656F6Eu && !vm_read8(p + 4)) return true;
    }
    return false;
}
void order(uint32_t m, bool shown)
{
    const uint32_t b = vm_read32(m + 0xE0), e = vm_read32(m + 0xE4), n = (e - b) / 4;
    if (b < 0x10000 || b >= 0x40000000 || n < PLACE + 4 || n > 32) return;
    uint32_t at = 0; while (at < n && !neon_line(vm_read32(b + 4 * at))) at++;
    if (at == n) return;
    const uint32_t line = vm_read32(b + 4 * at);
    const uint32_t to = shown ? PLACE : n - 1; if (at == to) return;
    const uint32_t on = vm_read32(m + 0xF0);                            /* the highlight stays on its line */
    const auto place = [b](uint32_t k) { const uint32_t w = vm_read32(vm_read32(b + 4 * k)), o = good(w) ? vm_read32(w + 0x10) : 0; return good(o) ? o + 0x28 : 0; };
    float y[32]; for (uint32_t k = 0; k < n; k++) { if (!good(vm_read32(b + 4 * k)) || !place(k)) return; y[k] = rf(place(k)); }
    for (; at < to; at++) vm_write32(b + 4 * at, vm_read32(b + 4 * (at + 1)));
    for (; at > to; at--) vm_write32(b + 4 * at, vm_read32(b + 4 * (at - 1)));
    vm_write32(b + 4 * to, line);
    for (uint32_t k = 0; k < n; k++) wf(place(k), y[k]);                /* where the lines stand was settled when the menu was made */
    if (on >= PLACE && on < n) vm_write32(m + 0xF0, shown ? (on + 1 < n ? on + 1 : on) : (on > PLACE ? on - 1 : on));
}
/* numbers for the menu: is the line shown (offsety), how many lines are there (offsetx); and the mark never gets the highlight */
void tell(uint32_t w, float v, uint32_t m)
{
    if (const uint32_t n = m ? (vm_read32(m + 0xE4) - vm_read32(m + 0xE0)) / 4 : 0, at = vm_read32(w + 0x10); n > PLACE && n <= 32 && good(at)) {
        const float lines = (float)n - (v > 0 ? 0.f : 1.f);
        if (rf(at + 0x24) != lines) wf(at + 0x24, lines);
    }
    const uint32_t o = vm_read32(w + 0x10), f = vm_read32(w + 4);
    if (o >= 0x10000 && o < 0x40000000 && rf(o + 0x28) != v) wf(o + 0x28, v);
    if (f & 0x40000) vm_write32(w + 4, f & ~0x40000u);
}
/* One colour for all cars was kept as three numbers. It belongs to the car that was saved about when it was chosen. */
std::string whose(const std::string& at)
{
    namespace fs = std::filesystem; std::error_code e; std::string best; const auto t = fs::last_write_time(at, e); if (e) return best;
    auto least = fs::file_time_type::duration::max();
    for (const auto& u : fs::directory_iterator(fs::path(at).parent_path() / "game" / cellGame_get_title_id() / "USRDIR/Liveries", e)) {
        if (u.path().filename() == "Cache") continue;
        std::error_code e2;
        for (const auto& f : fs::directory_iterator(u.path(), e2)) {
            std::error_code e3; const std::string n = f.path().stem().string();
            if (f.path().extension() != ".ins" || n.size() != 4) continue;
            auto d = fs::last_write_time(f.path(), e3) - t; if (e3) continue;
            if (d < d.zero()) d = -d;
            if (d < least) { least = d; best = n; }
        }
    }
    return best;
}
bool fits(const float* v) { for (int i = 0; i < 3; i++) if (!(v[i] >= 0 && v[i] <= 100)) return false; return true; }
void start()
{
    std::lock_guard<std::mutex> l(s_lock); const std::string at = file();
    if (FILE* f = fopen(at.c_str(), "r")) {
        char line[96], n[32]; float v[3];
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "%f %f %f", &v[0], &v[1], &v[2]) == 3 && fits(v)) { s_old = car(whose(at), v); s_have_old = !s_old.plain; }
            else if (sscanf(line, "%31s %f %f %f", n, &v[0], &v[1], &v[2]) == 4 && fits(v)) {
                if (*n == '?') { s_old = car(n + 1, v); s_have_old = true; } else s_cars.push_back(car(n, v));
            }
        }
        fclose(f);
    }
    if (const char* t = getenv("MSA_NEON_SET")) { float v[3]; if (sscanf(t, "%f,%f,%f", &v[0], &v[1], &v[2]) == 3) { s_test = car("", v); s_have_test = true; } }
    g_neon_pick = pick;
}
void save()
{
    s_dirty = false; const std::string at = file(), tmp = at + ".new"; std::lock_guard<std::mutex> l(s_lock);
    if (FILE* f = fopen(tmp.c_str(), "w")) {
        bool ok = true;
        for (const Car& c : s_cars) if (!c.plain) ok &= fprintf(f, "%s %g %g %g\n", c.model.c_str(), c.v[0], c.v[1], c.v[2]) > 0;
        if (s_have_old) ok &= fprintf(f, "?%s %g %g %g\n", s_old.model.c_str(), s_old.v[0], s_old.v[1], s_old.v[2]) > 0;
        if (!fclose(f) && ok) rename(tmp.c_str(), at.c_str());
    }
}
const int s_ask = [] { const char* e = getenv("MSA_NEON"); const int v = e ? atoi(e) : -1; if (v > 0) start(); return v; }();
} // namespace

/* a menu is about to be drawn: the garage's comes before neon_on */
void msa_neon_menu(uint32_t w) { s_menu = w; }
/* a slider is about to be drawn */
void msa_neon_slider(uint32_t w)
{
    if (!s_ask) return;
    const uint32_t p = vm_read32(w + NAME); char n[16] = {};
    if (p < 0x10000 || p >= 0x40000000) return;
    for (int i = 0; i < 15 && (n[i] = (char)vm_read8(p + (uint32_t)i)); i++) {}
    if (strncmp(n, "neon_", 5)) return;
    if (!g_neon_pick) start();
    const int64_t now = now_ms();
    if (s_dirty && now - s_changed > 300) save();
    if (const std::string m = garage(); !m.empty() && m != s_car) {     /* another car: the sliders are to show its colour */
        s_car = m; Car c; std::lock_guard<std::mutex> l(s_lock); const bool have = find(m, c);
        for (int i = 0; i < 3; i++) { s_part[i].now = have ? c.v[i] : s_part[i].plain; s_part[i].seen = 0; }
    }
    if (!strcmp(n, "neon_on")) {                /* are they on the car? then they were drawn a moment ago */
        static uint32_t draws; static int64_t last = -10000;
        if (draws != g_neon_draws) { draws = g_neon_draws; last = now; }
        const float v = now - last < 700 ? 1.f : 0.f;
        if (s_menu) order(s_menu, v > 0);
        tell(w, v, s_menu);
        s_menu = 0; return;
    }
    if (!strcmp(n, "neon_hue")) if (const uint32_t o = vm_read32(w + 0x10); good(o)) {
        static float at = -1; const float y = rf(o + 0x28);
        if (y < .99f) at = y;
        else if (at >= 0) { wf(o + 0x28, at); for (Part& r : s_part) { r.now = r.plain; r.seen = 0; } s_dirty = true; s_changed = now; keep(); }
    }
    for (Part& q : s_part) if (!strcmp(n, q.name)) {
        if (now - q.seen > 400) wf(w + VALUE, q.now);       /* the screen was opened: the sliders stand where they were left */
        else if (const float v = rf(w + VALUE); fabsf(v - q.now) > .01f && v >= rf(w + LOW) && v <= rf(w + HIGH)) { q.now = v; s_dirty = true; s_changed = now; keep(); }
        q.seen = now;
    }
}
