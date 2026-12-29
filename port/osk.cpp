/* The PS3's on-screen keyboard (cellOskDialog), as a window of our own over the picture.
 *
 * The game opens it for the clan tag, the names of vehicles and the like, and then waits for the text.
 * repo/libs/misc/cellOskDialog.c keeps the console's side of it; here is what a person sees and touches:
 * type on the keyboard, click the keys with the mouse, or walk over them with the pad.
 * While it is open the game gets no buttons, as on the console, and none that is still held when it closes.
 *
 * MSA_OSK_FILE=<file>: input for tests, one command a line: t <text>, k enter|esc|back, m <x> <y> (0..1 of
 * the window), c (click). The file is emptied once it has been read. A run without a window can type with it too. */
#include "ppu_recomp.h"
#include "osk_font.h"
#if (defined(__linux__) || defined(PS3_MINGW))
#include <SDL2/SDL.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));

namespace {
constexpr int W = 1840, H = 920, R = 40, EDGE = 48, GAP = 12, KEYW = 147, KEYH = 104, TOP = 244, COLS = 11;
enum Act { CHAR, CASE, LANG, SPACE, ERASE, CANCEL, DONE };
struct Key { int x, y, w, h, row; Act act; char16_t ch; };
const char16_t* const LAT = u"1234567890-QWERTYUIOP_ASDFGHJKL.@ZXCVBNM,!?&";
const char16_t* const CYR = u"1234567890-ЙЦУКЕНГШЩЗХФЫВАПРОЛДЖЭЯЧСМИТЬБЮЪЁ";

std::mutex mu;
std::atomic<bool> s_open{false}, s_blank{false}, s_window{false};
bool s_done, s_ok, s_settle, s_dirty, s_cyr, s_caps, s_by_pad, s_no_space, s_plain;
std::u16string s_text, s_prompt; uint32_t s_limit;
std::vector<Key> s_keys; int s_sel;
uint32_t s_was; int64_t s_again;                         /* the pad: buttons held before, when a held direction moves on */
int s_px, s_py, s_step = 2, s_ew, s_eh;                  /* where the window's picture has us: corner, 1/step of full size, its size */

int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
bool russian()
{
    static const bool ru = [] { for (const char* n : { "PS3_LANG", "LC_ALL", "LC_MESSAGES", "LANG" }) { const char* e = getenv(n); if (e && *e) return !strncmp(e, "ru", 2) || !strcmp(e, "8"); } return false; }();
    return ru;
}
const char16_t* tr(const char16_t* ru, const char16_t* en) { return russian() ? ru : en; }

/* ---- letters */
struct Font { const osk_glyph* g; int n; const uint8_t* px; };
const Font BIG = { osk_key, (int)(sizeof osk_key / sizeof *osk_key), osk_key_px }, SMALL = { osk_small, (int)(sizeof osk_small / sizeof *osk_small), osk_small_px };
const osk_glyph* glyph(const Font& f, unsigned c) { for (int i = 0; i < f.n; i++) if (f.g[i].ch == c) return f.g + i; return nullptr; }
char16_t low(char16_t c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 0x410 && c <= 0x42F)) return (char16_t)(c + 32);
    return c == 0x401 ? (char16_t)0x451 : c;
}

/* ---- the keys */
/* The clan tag, the only text of up to 3 characters: the game (func_00527438) silently drops one with anything but
 * A-Z, a-z and 0-9 in it. A letter typed with the Russian layout on becomes the Latin one of the same key. */
bool plain(char32_t c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
char32_t same_key(char32_t c)
{
    static const char16_t ru[] = u"йцукенгшщзфывапролдячсмить"; static const char en[] = "qwertyuiopasdfghjklzxcvbnm";
    for (int i = 0; ru[i]; i++) { if (c == ru[i]) return (unsigned char)en[i]; if (c == (char32_t)(ru[i] - 32)) return (unsigned char)(en[i] - 32); }
    return c;
}
bool usable(const Key& k) { return !s_plain || (k.act == CHAR ? plain(k.ch) : k.act != LANG && k.act != SPACE); }
void lay()
{
    const char16_t* const all = s_cyr ? CYR : LAT; s_keys.clear();
    for (int i = 0; i < 4 * COLS; i++)
        s_keys.push_back({ EDGE + i % COLS * (KEYW + GAP), TOP + i / COLS * (KEYH + GAP), KEYW, KEYH, i / COLS, CHAR, s_caps ? all[i] : low(all[i]) });
    static const struct { Act a; int cols; } last[] = { { CASE, 1 }, { LANG, 2 }, { SPACE, 2 }, { ERASE, 2 }, { CANCEL, 2 }, { DONE, 2 } };
    int c = 0;
    for (const auto& k : last) { s_keys.push_back({ EDGE + c * (KEYW + GAP), TOP + 4 * (KEYH + GAP), k.cols * (KEYW + GAP) - GAP, KEYH, 4, k.a, 0 }); c += k.cols; }
    s_dirty = true;
}
bool add(char32_t c)
{
    if (s_plain && !plain(c = same_key(c))) return false;
    if (c < 32 || c >= 0x800 || !glyph(BIG, c) || (c == ' ' && s_no_space) || s_text.size() >= s_limit) return false;   /* up to two bytes of UTF-8 a letter: what the game has room for */
    s_text += (char16_t)c; s_dirty = true; return true;
}
void finish(bool ok) { s_ok = ok; s_done = true; s_blank = true; s_open = false; s_dirty = true; }
void press(int i)
{
    if (i < 0 || i >= (int)s_keys.size()) return;
    const Key k = s_keys[(size_t)i];
    if (!usable(k)) return;
    switch (k.act) {
    case CHAR: add(k.ch); break;
    case CASE: s_caps = !s_caps; lay(); break;
    case LANG: s_cyr = !s_cyr; lay(); break;
    case SPACE: add(' '); break;
    case ERASE: if (!s_text.empty()) { s_text.pop_back(); s_dirty = true; } break;
    case CANCEL: finish(false); break;
    case DONE: finish(true); break;
    }
}
void move(int dx, int dy)
{
    const Key k = s_keys[(size_t)s_sel]; int best = s_sel, far = 1 << 30; const int row = (k.row + dy + 5) % 5, n = (int)s_keys.size();
    if (dx) { int from = s_sel, to = s_sel; while (from > 0 && s_keys[(size_t)from - 1].row == k.row) from--; while (to + 1 < n && s_keys[(size_t)to + 1].row == k.row) to++;
              do { best += dx; if (best < from) best = to; if (best > to) best = from; } while (best != s_sel && !usable(s_keys[(size_t)best])); }
    else for (int i = 0; i < n; i++) if (s_keys[(size_t)i].row == row && usable(s_keys[(size_t)i])) { const int d = abs(2 * s_keys[(size_t)i].x + s_keys[(size_t)i].w - 2 * k.x - k.w); if (d < far) { far = d; best = i; } }
    if (best != s_sel) { s_sel = best; s_dirty = true; }
}
void typed(const char* s)
{
    while (*s) {
        const unsigned char a = (unsigned char)*s++; char32_t c = a;
        int more = a >= 0xF0 ? 3 : a >= 0xE0 ? 2 : a >= 0xC0 ? 1 : 0;
        if (more) c = a & (0x3Fu >> more);
        while (more-- && *s) c = c << 6 | ((unsigned char)*s++ & 63u);
        add(c);
    }
}

/* ---- painting: 0xAARRGGBB, at twice the size of a 1080p screen */
uint32_t s_paint[W * H];
void dot(int x, int y, uint32_t c, unsigned a)
{
    if (x < 0 || y < 0 || x >= W || y >= H || !a) return;
    uint32_t& d = s_paint[y * W + x]; if (a >= 255) { d = 0xFF000000u | c; return; }
    uint32_t o = 0xFF000000u; for (int k = 0; k < 24; k += 8) o |= ((d >> k & 255u) * (255 - a) + (c >> k & 255u) * a) / 255 << k;
    d = o;
}
void box(int x, int y, int w, int h, int r, uint32_t c)
{
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        const float dx = i < r ? (float)(r - i) - .5f : i >= w - r ? (float)(i - (w - r)) + .5f : 0, dy = j < r ? (float)(r - j) - .5f : j >= h - r ? (float)(j - (h - r)) + .5f : 0;
        float a = 1; if (dx > 0 && dy > 0) { a = (float)r + .5f - __builtin_sqrtf(dx * dx + dy * dy); a = a < 0 ? 0 : a > 1 ? 1 : a; }
        dot(x + i, y + j, c, (unsigned)(a * 255));
    }
}
int text(const Font& f, int x, int y, uint32_t c, const char16_t* s, bool draw = true)      /* y: the base line; returns the x after it */
{
    for (; *s; s++) {
        const osk_glyph* g = glyph(f, *s); if (!g) g = glyph(f, '?');
        const int stride = (g->w + 1) / 2;
        if (draw) for (int j = 0; j < g->h; j++) for (int k = 0; k < g->w; k++) { const unsigned v = f.px[g->at + (unsigned)(j * stride + k / 2)]; dot(x + g->x + k, y + g->y + j, c, (k & 1 ? v & 15u : v >> 4) * 17u); }
        x += g->adv;
    }
    return x;
}
void centred(const Font& f, const Key& k, uint32_t c, const char16_t* s) { text(f, k.x + (k.w - text(f, 0, 0, 0, s, false)) / 2, k.y + k.h / 2 + (&f == &BIG ? 19 : 13), c, s); }
void paint()
{
    enum : uint32_t { BG = 0x16171A, FIELD = 0x0C0D0F, KEY = 0x2B2D33, DEEP = 0x212328, INK = 0xFFFFFF, DIM = 0x9A9DA6, HOT = 0xFFC800, DARK = 0x141414, OFF = 0x55585F };
    for (uint32_t& p : s_paint) p = 0xFF000000u | BG;
    std::u16string head = s_prompt.empty() ? tr(u"Введи текст", u"Enter text") : s_prompt;
    while (head.size() > 1 && text(BIG, 0, 0, 0, head.c_str(), false) > W - 2 * EDGE) head.pop_back();
    text(BIG, EDGE, 84, INK, head.c_str());
    box(EDGE, 116, W - 2 * EDGE, 100, 18, FIELD);
    size_t from = 0; while (from < s_text.size() && text(BIG, 0, 0, 0, s_text.c_str() + from, false) > W - 2 * EDGE - 230) from++;
    const int end = text(BIG, EDGE + 28, 185, INK, s_text.c_str() + from);
    box(end + 4, 138, 4, 56, 0, HOT);
    char n[24]; snprintf(n, sizeof n, "%u / %u", (unsigned)s_text.size(), s_limit);
    std::u16string count; for (const char* p = n; *p; p++) count += (char16_t)*p;
    text(SMALL, W - EDGE - 28 - text(SMALL, 0, 0, 0, count.c_str(), false), 179, DIM, count.c_str());
    for (int i = 0; i < (int)s_keys.size(); i++) {
        const Key& k = s_keys[(size_t)i]; const bool on = i == s_sel; const uint32_t ink = on ? DARK : usable(k) ? INK : OFF;
        box(k.x, k.y, k.w, k.h, 16, on ? HOT : k.act == CHAR && usable(k) ? KEY : DEEP);
        const char16_t one[2] = { k.ch, 0 };
        switch (k.act) {
        case CHAR: centred(BIG, k, ink, one); break;
        case CASE: centred(BIG, k, ink, s_cyr ? (s_caps ? u"аб" : u"АБ") : s_caps ? u"ab" : u"AB"); break;
        case LANG: centred(SMALL, k, ink, s_cyr ? u"English" : u"Русский"); break;
        case SPACE: centred(SMALL, k, ink, tr(u"Пробел", u"Space")); break;
        case ERASE: centred(SMALL, k, ink, tr(u"Стереть", u"Delete")); break;
        case CANCEL: centred(SMALL, k, ink, tr(u"Отмена", u"Cancel")); break;
        case DONE: centred(SMALL, k, ink, tr(u"Готово", u"Done")); break;
        }
    }
    text(SMALL, EDGE, 878, DIM, s_by_pad ? (s_plain ? tr(u"Латинские буквы и цифры.  START готово     R1 регистр", u"Latin letters and digits.  START done     R1 case")
                                                    : tr(u"START готово     L1 язык     R1 регистр", u"START done     L1 language     R1 case"))
                                         : s_plain ? tr(u"Латинские буквы и цифры.  Enter — готово,  Esc — отмена", u"Latin letters and digits.  Enter — done,  Esc — cancel") : tr(u"Печатай на клавиатуре.  Enter — готово,  Esc — отмена", u"Type on the keyboard.  Enter — done,  Esc — cancel"));
}

/* ---- the mouse and tests */
bool on_key(int i, float px, float py)                   /* a pixel of the window's picture */
{
    const int x = (int)((px - (float)s_px) * (float)s_step), y = (int)((py - (float)s_py) * (float)s_step); const Key& k = s_keys[(size_t)i];
    return x >= k.x - GAP / 2 && x < k.x + k.w + GAP / 2 && y >= k.y - GAP / 2 && y < k.y + k.h + GAP / 2;
}
void point(float px, float py)
{
    for (int i = 0; i < (int)s_keys.size(); i++) if (i != s_sel && on_key(i, px, py) && usable(s_keys[(size_t)i])) { s_sel = i; s_dirty = true; break; }
}
void by_pad(bool on) { if (s_by_pad != on) { s_by_pad = on; s_dirty = true; } }
void key(int sym) { if (sym == SDLK_ESCAPE) finish(false); else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) finish(true); else if (sym == SDLK_BACKSPACE && !s_text.empty()) { s_text.pop_back(); s_dirty = true; } }
const char* test_file() { static const char* const f = getenv("MSA_OSK_FILE"); return f; }
int on_event(SDL_Window* win, const SDL_Event* e);
/* with a window the commands go the way of its events (not through SDL_PushEvent: sdl2-compat dies of a text event) */
void test_event(SDL_Window* win, const char* l, float x, float y)
{
    SDL_Event e; memset(&e, 0, sizeof e);
    int iw = 1, ih = 1; SDL_GetWindowSize(win, &iw, &ih); const float ww = (float)iw, wh = (float)ih;
    if (l[0] == 't') { e.type = SDL_TEXTINPUT; snprintf(e.text.text, sizeof e.text.text, "%s", l + 2); }
    else if (l[0] == 'k') { e.type = SDL_KEYDOWN; e.key.keysym.sym = !strcmp(l + 2, "enter") ? SDLK_RETURN : !strcmp(l + 2, "esc") ? SDLK_ESCAPE : SDLK_BACKSPACE; }
    else if (l[0] == 'm') { e.type = SDL_MOUSEMOTION; e.motion.x = (int)(x * ww); e.motion.y = (int)(y * wh); }
    else { e.type = SDL_MOUSEBUTTONDOWN; e.button.button = SDL_BUTTON_LEFT; e.button.x = (int)(x * ww); e.button.y = (int)(y * wh); }
    on_event(win, &e);
}
void test_input(SDL_Window* win = nullptr)
{
    FILE* f = fopen(test_file(), "r+"); if (!f) return;
    char l[256]; static float x, y; bool any = false;
    while (s_open && fgets(l, sizeof l, f)) {
        any = true; l[strcspn(l, "\n")] = 0;
        if (s_window) { sscanf(l, "m %f %f", &x, &y); test_event(win, l, x, y); }
        else if (l[0] == 't') typed(l + 2);
        else if (l[0] == 'k') key(!strcmp(l + 2, "enter") ? SDLK_RETURN : !strcmp(l + 2, "esc") ? SDLK_ESCAPE : SDLK_BACKSPACE);
        else if (l[0] == 'm' && sscanf(l + 1, "%f %f", &x, &y) == 2) { by_pad(false); point(x * (float)s_ew, y * (float)s_eh); }
        else if (l[0] == 'c' && on_key(s_sel, x * (float)s_ew, y * (float)s_eh)) press(s_sel);
    }
    fclose(f); if (any) if (FILE* e = fopen(test_file(), "w")) fclose(e);
    static const char* const dump = getenv("MSA_OSK_DUMP");     /* the painted window as a .ppm, for tests without one */
    if (dump && s_dirty && s_open && !s_window) {
        s_dirty = false; paint();
        if (FILE* o = fopen(dump, "wb")) { fprintf(o, "P6 %d %d 255\n", W, H); for (const uint32_t p : s_paint) { const unsigned char c[3] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p }; fwrite(c, 1, 3, o); } fclose(o); }
    }
}
int on_event(SDL_Window* win, const SDL_Event* e)
{
    switch (e->type) {
    case SDL_TEXTINPUT: if (!s_settle) { by_pad(false); typed(e->text.text); } return 1;
    case SDL_KEYDOWN: {
        const int sym = e->key.keysym.sym;
        if (sym == SDLK_F9 || sym == SDLK_F10 || sym == SDLK_F11 || (sym == SDLK_RETURN && e->key.keysym.mod & KMOD_ALT)) return 0;
        if (s_settle || (e->key.repeat && sym != SDLK_BACKSPACE)) return 1;
        by_pad(false);
        if (sym == SDLK_v && e->key.keysym.mod & KMOD_CTRL) { if (char* t = SDL_GetClipboardText()) { typed(t); SDL_free(t); } }
        else key(sym);
        return 1; }
    case SDL_KEYUP: case SDL_MOUSEBUTTONUP: case SDL_MOUSEWHEEL: return 1;
    case SDL_MOUSEMOTION: case SDL_MOUSEBUTTONDOWN: {
        int w = 0, h = 0; SDL_GetWindowSize(win, &w, &h); if (w < 1 || h < 1 || !s_ew) return 1;
        const bool click = e->type == SDL_MOUSEBUTTONDOWN;
        const float x = (float)(click ? e->button.x : e->motion.x) * (float)s_ew / (float)w, y = (float)(click ? e->button.y : e->motion.y) * (float)s_eh / (float)h;
        by_pad(false); point(x, y);
        if (click && e->button.button == SDL_BUTTON_LEFT && on_key(s_sel, x, y)) press(s_sel);
        return 1; }
    }
    return 0;
}
}

/* ---- for repo/libs/misc/cellOskDialog.c */
extern "C" int ps3_osk_host_open(const uint16_t* prompt, const uint16_t* init, uint32_t limit, uint32_t prohibit)
{
    if (!s_window && !test_file()) return 0;
    std::lock_guard<std::mutex> l(mu);
    s_prompt.clear(); s_text.clear();
    for (; prompt && *prompt; prompt++) s_prompt += (char16_t)*prompt;
    for (; init && *init && s_text.size() < limit; init++) s_text += (char16_t)*init;
    s_limit = limit; s_no_space = prohibit & 1; s_plain = limit == 3; s_caps = true; s_cyr = false;
    for (const char16_t c : s_text) { if (c >= 0x400 && c < 0x500) s_cyr = true; if (low(c) == c && ((c >= 'a' && c <= 'z') || c >= 0x430)) s_caps = false; }
    s_done = s_ok = false; s_settle = true; s_sel = COLS; s_was = ~0u;
    if (!s_window) { s_ew = 1920; s_eh = 1080; s_px = (s_ew - W / 2) / 2; s_py = (s_eh - H / 2) / 2; }      /* a test: as on a 1080p screen */
    lay(); s_open = true; s_blank = true;
    return 1;
}
/* 0: still typing, 1: done, 2: cancelled */
extern "C" int ps3_osk_host_result(uint16_t* out, uint32_t max)
{
    std::lock_guard<std::mutex> l(mu);
    if (!s_done) return 0;
    uint32_t n = 0; for (; n < max && n < s_text.size(); n++) out[n] = s_text[n];
    out[n] = 0;
    return s_ok ? 1 : 2;
}
extern "C" void ps3_osk_host_close(void) { std::lock_guard<std::mutex> l(mu); s_open = false; s_dirty = true; }

/* ---- for repo/libs/input/cellPad.c: buttons of a real pad (or a test), everything held, a tilted stick as directions.
 * Returns 1 if the game must not see any of it. */
extern "C" int msa_osk_pad(uint32_t pad, uint32_t all)
{
    if (!s_blank) return 0;
    std::lock_guard<std::mutex> l(mu);
    if (test_file() && s_open && !s_window) test_input();
    if (!s_open) { if (!all) s_blank = false; return 1; }
    const uint32_t down = pad & ~s_was; const int64_t now = now_ms();
    s_was = pad;
    uint32_t go = down & 0xF0; if (go) s_again = now + 380; else if ((pad & 0xF0) && now >= s_again) { go = pad & 0xF0; s_again = now + 90; }
    if (down) by_pad(true);
    if (go & 0x10) move(0, -1); else if (go & 0x40) move(0, 1);
    if (go & 0x20) move(1, 0); else if (go & 0x80) move(-1, 0);
    if (down & 0x0400 && !s_plain) { s_cyr = !s_cyr; lay(); }
    if (down & 0x0800) { s_caps = !s_caps; lay(); }
    if (down & 0x1000) add(' ');
    if (down & 0x8000 && !s_text.empty()) { s_text.pop_back(); s_dirty = true; }
    if (down & 0x4000) press(s_sel);
    if (s_open && down & 0x2000) finish(false);
    if (s_open && down & 0x0008) finish(true);
    return 1;
}

/* ---- for the window (repo/libs/video/rsx_vulkan_backend.c) and its arrow (menu_cursor.cpp) */
extern "C" int msa_osk_active(void) { return s_open; }
extern "C" int msa_osk_pointer(void) { return !s_by_pad; }
/* an event of the window, or none: once after each round of them. Returns 1 if nobody else may have it. */
extern "C" int msa_osk_event(SDL_Window* win, const SDL_Event* e)
{
    if (!s_open) return 0;
    std::lock_guard<std::mutex> l(mu);
    if (!s_open) return 0;
    if (!e) {
        if (!SDL_IsTextInputActive()) SDL_StartTextInput();
        /* the key that chose the menu's line is still down: its repeats are not text */
        if (s_settle) { int n = 0; const Uint8* k = SDL_GetKeyboardState(&n); bool held = false; for (int i = 0; i < n; i++) held |= k[i]; if (!held) s_settle = false; }
        if (test_file() && !s_settle) test_input(win);
        return 0;
    }
    return on_event(win, e);
}
/* the picture: its size, and a fresh one into out if it changed (1/step of full size; bgr: byte order B G R A) */
extern "C" void msa_osk_size(int* w, int* h, int* r) { *w = W; *h = H; *r = R; }
extern "C" void msa_osk_window(void) { s_window = true; }
extern "C" int msa_osk_picture(uint32_t* out, int step, int bgr, int x, int y, int ew, int eh)
{
    std::lock_guard<std::mutex> l(mu);
    if (s_step != step) s_dirty = true;
    s_px = x; s_py = y; s_step = step; s_ew = ew; s_eh = eh;
    if (!s_dirty) return 0;
    s_dirty = false; paint();
    for (int j = 0; j < H / step; j++) for (int i = 0; i < W / step; i++) {
        unsigned r = 0, g = 0, b = 0;
        for (int v = 0; v < step; v++) for (int u = 0; u < step; u++) { const uint32_t p = s_paint[(j * step + v) * W + i * step + u]; r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255; }
        const unsigned n = (unsigned)(step * step); r /= n; g /= n; b /= n;
        out[j * (W / step) + i] = 0xFF000000u | (bgr ? r << 16 | g << 8 | b : b << 16 | g << 8 | r);
    }
    return 1;
}

/* ---- cellL10n: the two conversions the game does around the keyboard; it sends the closing zero along */
static int put16(uint32_t at, uint32_t* n, uint32_t max, uint32_t v) { if (*n >= max) return 0; vm_write16(at + 2 * (*n)++, (uint16_t)v); return 1; }
static int put8(uint32_t at, uint32_t* n, uint32_t max, uint32_t v) { if (*n >= max) return 0; vm_write8(at + (*n)++, (uint8_t)v); return 1; }
enum { L10N_OK = 0, L10N_BAD_SOURCE = 1, L10N_NO_ROOM = 2 };
static void hle_UTF8stoUTF16s(ppu_context* c)            /* (src, &src bytes, dst, &dst units) */
{
    const uint32_t src = (uint32_t)c->gpr[3], sn = (uint32_t)c->gpr[4], dst = (uint32_t)c->gpr[5], dn = (uint32_t)c->gpr[6];
    const uint32_t len = vm_read32(sn), max = vm_read32(dn); uint32_t n = 0, rc = L10N_OK;
    for (uint32_t i = 0; i < len && !rc;) {
        const uint32_t a = vm_read8(src + i++), more = a >= 0xF0 ? 3 : a >= 0xE0 ? 2 : a >= 0xC0 ? 1 : 0;
        if ((a >= 0x80 && !more) || a >= 0xF8 || i + more > len) { rc = L10N_BAD_SOURCE; break; }
        uint32_t v = more ? a & (0x3Fu >> more) : a;
        for (uint32_t k = 0; k < more; k++) { const uint32_t b = vm_read8(src + i++); if ((b & 0xC0) != 0x80) rc = L10N_BAD_SOURCE; v = v << 6 | (b & 63u); }
        if (rc) break;
        if (v >= 0x10000 ? !(n + 2 <= max && put16(dst, &n, max, 0xD800 + ((v - 0x10000) >> 10)) && put16(dst, &n, max, 0xDC00 + ((v - 0x10000) & 0x3FF))) : !put16(dst, &n, max, v)) rc = L10N_NO_ROOM;
    }
    vm_write32(dn, n); c->gpr[3] = rc;
}
static void hle_UTF16stoUTF8s(ppu_context* c)            /* (src, &src units, dst, &dst bytes) */
{
    const uint32_t src = (uint32_t)c->gpr[3], sn = (uint32_t)c->gpr[4], dst = (uint32_t)c->gpr[5], dn = (uint32_t)c->gpr[6];
    const uint32_t len = vm_read32(sn), max = vm_read32(dn); uint32_t n = 0, rc = L10N_OK;
    for (uint32_t i = 0; i < len; ) {
        uint32_t v = vm_read16(src + 2 * i++);
        if (v >= 0xD800 && v < 0xE000) {
            const uint32_t w = v < 0xDC00 && i < len ? vm_read16(src + 2 * i++) : 0;
            if (w < 0xDC00 || w >= 0xE000) { rc = L10N_BAD_SOURCE; break; }
            v = 0x10000 + ((v - 0xD800) << 10) + (w - 0xDC00);
        }
        const uint32_t more = v < 0x80 ? 0 : v < 0x800 ? 1 : v < 0x10000 ? 2 : 3;
        if (n + 1 + more > max) { rc = L10N_NO_ROOM; break; }
        put8(dst, &n, max, more ? (0xFF00u >> (more + 1) & 0xFFu) | v >> 6 * more : v);
        for (uint32_t k = more; k-- > 0;) put8(dst, &n, max, 0x80 | (v >> 6 * k & 63u));
    }
    vm_write32(dn, n); c->gpr[3] = rc;
}
void msa_osk_register()
{
    ps3_hle_register_ctx(0xF7681B9Au, "UTF8stoUTF16s", hle_UTF8stoUTF16s);
    ps3_hle_register_ctx(0xE6F5711Bu, "UTF16stoUTF8s", hle_UTF16stoUTF8s);
}
#else
void msa_osk_register() {}
#endif
