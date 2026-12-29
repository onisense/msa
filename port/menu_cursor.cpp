/* The mouse in the game's menus (MSA_CURSOR=0 turns it off).
 *
 * The game draws its menus as a tree of widgets, positions in fractions of the 1280x720 picture. While the mouse is in
 * use every widget is noted as it is drawn (func_0077C6AC, called once for each of them), so what lies under the arrow
 * is known without a list of screens: lines of menus, grids and tables, single elements that can take the focus, button hints.
 *
 * Pointing at a thing only lights it up: it grows a little and a grey line turns white while the arrow is on it, and what the game has chosen stays chosen. A click
 * moves the game's own highlight there with the game's own functions, so the animation, the sound and the description are those of a
 * pad, and presses the pad's button: left = cross, or left/right on a line that holds a value; right = circle; the wheel = up/down or
 * the value. In a grid or a table (vehicles, races) the first click chooses, for the picture and the words that go with it, and a click
 * on what is chosen goes in. MSA_CURSOR_HOVER=<percent>: how much a thing grows (10; 0: not at all). */
#include "ppu_recomp.h"
#if (defined(__linux__) || defined(PS3_MINGW))
#include <SDL2/SDL.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" void ps3_indirect_call(ppu_context*);
extern "C" double rsx_vk_wide(void);
extern "C" void __real__Z13func_0077C6ACP11ppu_context(ppu_context*);
extern "C" void __real__Z13func_00785228P11ppu_context(ppu_context*);

namespace {
enum : uint32_t { VT_MENU = 0x0109e788, VT_GRID = 0x0109dfd0, VT_TABLE = 0x0109f378, VT_LIST = 0x0109e418, VT_SLIDER = 0x0109f078,
                  VT_CHECK = 0x0109d9d8, VT_PROMPT = 0x0109d6e8, VT_IMAGE = 0x0109e140, XFORMS = 0x012ecf5c, SOUNDS = 0x01349c5c };
enum : uint32_t { P_UP = 1, P_DOWN = 2, P_LEFT = 4, P_RIGHT = 8, P_CROSS = 16, P_CIRCLE = 32, P_SQUARE = 64, P_TRIANGLE = 128, P_L1 = 256, P_R1 = 512, P_START = 1024, P_SELECT = 2048, P_L2 = 4096, P_R2 = 8192 };

int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

/* ---- from the window's thread */
std::atomic<float> m_x{-1}, m_y{-1};                    /* in the picture, 0..1 */
std::atomic<int64_t> m_moved{0}, m_menu{0}, m_hover{0}; /* when: the mouse was used, a menu was up, a line was under the arrow */
std::atomic<uint32_t> m_moves{0}, m_left{0}, m_right{0};
std::atomic<bool> m_held{false};                        /* the left button is down */
std::atomic<int> m_wheel{0};
std::atomic<bool> m_pad{false};                         /* the pad was used after the mouse */
bool enabled() { static const bool on = !getenv("MSA_CURSOR") || atoi(getenv("MSA_CURSOR")); return on; }
bool in_use() { return enabled() && now_ms() - m_moved.load(std::memory_order_relaxed) < 21000; }

/* ---- presses for the pad: a queue, each held 70 ms with 60 ms between them */
std::atomic<uint32_t> q_word[16]; std::atomic<uint32_t> q_in{0}, q_out{0};
void press(uint32_t b) { const uint32_t i = q_in.load(); if (i - q_out.load() < 8) { q_word[i & 15] = b; q_in = i + 1; } }

/* ---- the menus */
struct Rect { float x, y, w, h; };
struct Seen { uint32_t w, vt; int depth; Rect r; };
Seen s_seen[1500]; int s_n;
uint32_t s_drawn[32]; int s_drawns;                     /* the screens of this frame */
enum Kind { ONE, MENU, GRID, TABLE, HINT };
struct Item { Rect r, own; Kind kind; uint32_t w; int a, b; uint32_t vt, child; };    /* w: what takes the focus; a, b: line or column and row, a hint's button */
struct Top { uint32_t screen, focus; int n, behind; bool race; Item it[500]; Rect back[24]; } s_top, s_next;    /* back: the lines of the screen behind a small window */

float rf(uint32_t a) { const uint32_t v = vm_read32(a); float f; memcpy(&f, &v, 4); return f; }
bool good(uint32_t a) { return a >= 0x10000 && a < 0x40000000 && !(a & 3); }

int find(uint32_t w) { for (int i = 0; i < s_n; i++) if (s_seen[i].w == w) return i; return -1; }
/* the widget with all that hangs on it */
Rect whole(int i)
{
    float x0 = s_seen[i].r.x, y0 = s_seen[i].r.y, x1 = x0 + s_seen[i].r.w, y1 = y0 + s_seen[i].r.h;
    for (int k = i + 1; k < s_n && s_seen[k].depth > s_seen[i].depth; k++) {
        const Rect& r = s_seen[k].r; if (r.w <= 0 || r.h <= 0 || r.w > 0.9f) continue;
        if (r.x < x0) x0 = r.x; if (r.x + r.w > x1) x1 = r.x + r.w;
    }
    return { x0, y0, x1 - x0, y1 - y0 };
}
void add(Top& t, const Item& i)
{
    if (i.kind == HINT) for (int k = 0; k < t.n; k++) if (t.it[k].kind == HINT && t.it[k].a == i.a && fabsf(t.it[k].r.x - i.r.x) < .002f && fabsf(t.it[k].r.y - i.r.y) < .002f) return;
    if (t.n < (int)(sizeof t.it / sizeof t.it[0]) && i.r.w > 0 && i.r.h > 0) t.it[t.n++] = i;
}
void lines(Top& t, uint32_t f)                          /* a menu, a grid or a table: its lines */
{
    const uint32_t vt = vm_read32(f); const int first = t.n;
    if (vt == VT_MENU) {
        const uint32_t v = vm_read32(f + 0xE0), e = vm_read32(f + 0xE4); const float high = rf(f + 0xB8);
        float x0 = 9, x1 = -9;
        for (uint32_t k = 0; good(v) && v + 4 * k < e && k < 256; k++) {
            const uint32_t p = vm_read32(v + 4 * k); if (!good(p)) continue;
            const uint32_t w = vm_read32(p); const int i = find(w); if (i < 0) continue;
            Rect r = whole(i); if (!(r.h > 0.005f && r.h < 0.2f)) r.h = high;
            if (r.x < x0) x0 = r.x; if (r.x + r.w > x1) x1 = r.x + r.w;
            add(t, { r, r, MENU, f, (int)k, 0, s_seen[i].vt, w });
        }
        for (int i = first; i < t.n; i++) {             /* a line is as wide as the menu and ends where the next one begins */
            Rect& r = t.it[i].r; r.x = x0; r.w = x1 - x0;
            for (int k = first; k < t.n; k++) { const float d = t.it[k].r.y - r.y; if (d > 0.01f && d < r.h) r.h = d; }
        }
    } else if (vt == VT_GRID) {
        const int cols = (int)vm_read32(f + 0xB8); int k = 0;
        for (uint32_t w = vm_read32(f + 0x20); good(w) && cols > 0 && k < 400; w = vm_read32(w + 0x28), k++) {
            const int i = find(w); if (i >= 0) { const Rect r = whole(i); add(t, { r, r, GRID, f, k % cols, k / cols, s_seen[i].vt, w }); }
        }
    } else {
        const int rows = (int)vm_read32(f + 0xB4), cols = (int)vm_read32(f + 0xB8); const uint32_t v = vm_read32(f + 0x114);
        for (int r = 0; good(v) && r < rows && r < 512; r++) {
            const uint32_t c = vm_read32(v + 24u * (uint32_t)r + 0xC); if (!good(c)) continue;
            for (int k = 0; k < cols && k < 16; k++) {
                const int i = find(vm_read32(c + 4u * (uint32_t)k)); if (i >= 0) { const Rect q = whole(i); add(t, { q, q, TABLE, f, k, r, s_seen[i].vt, s_seen[i].w }); }
            }
        }
    }
}
uint32_t button_of(uint32_t image)                      /* a hint's picture is named after its button */
{
    char n[40]; const uint32_t p = vm_read32(image + 0xB4); if (p < 0x10000 || p >= 0x40000000) return 0;
    int k = 0; for (; k < 39; k++) { const char c = (char)vm_read8(p + (uint32_t)k); if (!c) break; n[k] = c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; } n[k] = 0;
    static const struct { const char* name; uint32_t b; } B[] = { { "button_x.", P_CROSS }, { "button_cross", P_CROSS }, { "button_circle", P_CIRCLE },
        { "button_square", P_SQUARE }, { "button_triangle", P_TRIANGLE }, { "button_start", P_START }, { "button_select", P_SELECT },
        { "button_l1", P_L1 }, { "button_r1", P_R1 }, { "button_l2", P_L2 }, { "button_r2", P_R2 } };
    for (const auto& b : B) if (strstr(n, b.name)) return b.b;
    return 0;
}
void collect(uint32_t screen)
{
    Top& t = s_next;
    { const uint32_t p = vm_read32(screen + 0x44); char n[24] = {}; if (p >= 0x10000 && p < 0x40000000) for (int i = 0; i < 23 && (n[i] = (char)vm_read8(p + (uint32_t)i)); i++) {}
      if (strstr(n, "HUD") || strstr(n, "Hud")) t.race = true;
      static const bool log = getenv("MSA_CURSOR_LOG") != nullptr; static uint32_t told[64]; static int tolds;
      if (log) { bool known = tolds >= 64; for (int i = 0; i < tolds; i++) known |= told[i] == screen; if (!known) { told[tolds++] = screen; fprintf(stderr, "[cursor] screen %08X is %s\n", screen, n); } } }
    const uint32_t f = vm_read32(screen + 0x30);
    if (good(f) && find(f) >= 0) {                      /* the screen on top is the one that listens */
        int hints = 0; t.behind = 0;
        for (int i = 0; i < t.n; i++) if (t.it[i].kind == HINT) t.it[hints++] = t.it[i]; else if (t.behind < 24) t.back[t.behind++] = t.it[i].r;
        t.n = hints; t.screen = screen; t.focus = f;
        for (int i = 0; i < s_n; i++) if ((s_seen[i].vt == VT_MENU || s_seen[i].vt == VT_GRID || s_seen[i].vt == VT_TABLE) && (vm_read32(s_seen[i].w + 4) >> 16 & 0x84) == 4) lines(t, s_seen[i].w);
        const int held = t.n;                           /* what stands in a menu, a grid or a table is not an element of its own */
        for (int i = 0; i < s_n; i++) {
            const uint32_t w = s_seen[i].w, vt = s_seen[i].vt, flags = vm_read32(w + 4) >> 16;
            if (!(flags & 4) || flags & 0x80) continue;
            if (vt == VT_MENU || vt == VT_GRID || vt == VT_TABLE) continue;
            { bool in = false; for (int k = 0; k < held; k++) in |= t.it[k].child == w; if (in) continue; }
            const Rect own = s_seen[i].r; Rect r = whole(i);
            for (int k = i - 1; k >= 0; k--) if (s_seen[k].depth == s_seen[i].depth - 1) {      /* with its label, if they share a strip */
                const Rect p = whole(k); if (s_seen[k].r.h > 0.02f && s_seen[k].r.h < 0.11f && p.w < 0.8f && p.h < 0.13f) r = p;
                break;
            }
            add(t, { r, own, ONE, w, 0, 0, vt, 0 });
        }
    }
    for (int i = 0; i < s_n; i++) if (s_seen[i].vt == VT_PROMPT) {
        Item it{}; it.kind = HINT; it.child = s_seen[i].w;
        for (int k = i + 1; k < s_n && s_seen[k].depth > s_seen[i].depth; k++) {
            const Rect& q = s_seen[k].r; const uint32_t b = s_seen[k].vt == VT_IMAGE ? button_of(s_seen[k].w) : 0;
            if (b) { if (it.a) add(t, it); it.a = (int)b; it.r = q; }
            else if (it.a && q.w > 0) { const float x1 = fmaxf(it.r.x + it.r.w, q.x + q.w); it.r.x = fminf(it.r.x, q.x); it.r.w = x1 - it.r.x; }
        }
        if (it.a) add(t, it);
    }
}
/* ---- the thing under the arrow: how far it has lit up, 0..1, and the ones the arrow has just left */
struct Lit { uint32_t w; float v; int64_t t; } s_lit[8];
uint32_t s_over; int64_t s_over_at;                     /* what the arrow is on, and when that was last looked at */
float lit(uint32_t w)
{
    const int64_t now = now_ms(); const bool on = w == s_over && now - s_over_at < 100 && !m_pad.load(std::memory_order_relaxed);
    Lit* l = nullptr; for (Lit& k : s_lit) if (k.w == w) l = &k;
    if (!l) {
        if (!on) return 0;
        l = &s_lit[0]; for (Lit& k : s_lit) if (k.t < l->t) l = &k;       /* the one not drawn for longest: its screen may be gone */
        *l = { w, 0, now };
    }
    const float d = (float)(now - l->t) / (on ? 90.f : 160.f); l->t = now;
    l->v += on ? d : -d; if (l->v > 1) l->v = 1;
    if (l->v <= 0) { l->v = 0; if (!on) { l->w = 0; l->t = 0; return 0; } }
    return l->v * l->v * (3 - 2 * l->v);
}
/* A line of a menu that is not chosen is grey. Its light is one of its effects (+0x7C, +0x80; +4 the state, 3 at rest, +0x1C the
 * brightness, -1 the usual) and goes up to white under the arrow. Around the drawing of a line the game puts a brightness that is not
 * negative on a stack and takes it off again, so the number must not change in between (it did: the stack ran off and whole menus went
 * dark). Hence it is set when the menu itself comes, before any of its lines, for all of them. */
struct Bright { uint32_t light, wrote; int64_t t; } s_bright[32];
void brighten(uint32_t menu)
{
    enum : uint32_t { VT_LIGHT = 0x0105BE4C, USUAL = 0xBF800000 };
    const uint32_t v = vm_read32(menu + 0xE0), e = vm_read32(menu + 0xE4); const int64_t now = now_ms();
    for (uint32_t i = 0; good(v) && v + 4 * i < e && i < 256; i++) {
        const uint32_t p = vm_read32(v + 4 * i), w = good(p) ? vm_read32(p) : 0; if (!good(w)) continue;
        uint32_t l = 0; for (uint32_t k = 0; k < 2 && !l; k++) { l = vm_read32(w + 0x7C + 4 * k); if (!good(l) || vm_read32(l) != VT_LIGHT) l = 0; }
        if (!l) continue;
        Bright* b = nullptr; for (Bright& k : s_bright) if (k.light == l) b = &k;
        const uint32_t is = vm_read32(l + 0x1C); const bool ours = b && is == b->wrote;
        if (vm_read32(l + 4) != 3) { if (b) *b = {}; continue; }                       /* the game lights it itself */
        const float on = lit(w);
        if (on <= 0) { if (ours) vm_write32(l + 0x1C, USUAL); if (b) *b = {}; continue; }
        if (!ours && is != USUAL) continue;
        if (!b) { b = &s_bright[0]; for (Bright& k : s_bright) if (k.t < b->t) b = &k; }
        const float f = .65f + .35f * on; uint32_t u; memcpy(&u, &f, 4); vm_write32(l + 0x1C, u); *b = { l, u, now };
    }
}
/* the thing under the arrow is drawn a little larger, all that hangs on it with it: the game reads a widget's place right after the call
 * noted here (func_0077AFF4), so the place is put back when the next widget comes or the screen is done */
uint32_t s_grown, s_grown_was[2], s_grown_now[2];
void grown_back()
{
    if (!s_grown) return;
    for (uint32_t i = 0; i < 2; i++) if (vm_read32(s_grown + 0x3C + 4 * i) == s_grown_now[i]) vm_write32(s_grown + 0x3C + 4 * i, s_grown_was[i]);
    s_grown = 0;
}
void grow(uint32_t w)
{
    static const float much = (getenv("MSA_CURSOR_HOVER") ? (float)atof(getenv("MSA_CURSOR_HOVER")) : 10.f) * .01f;
    const uint32_t own = vm_read32(w + 0x10); const float v = good(own) ? lit(w) : 0; if (v <= 0) return;
    s_grown = own;
    for (uint32_t i = 0; i < 2; i++) { const float f = rf(own + 0x3C + 4 * i) * (1 + much * v); s_grown_was[i] = vm_read32(own + 0x3C + 4 * i); memcpy(&s_grown_now[i], &f, 4); vm_write32(own + 0x3C + 4 * i, s_grown_now[i]); }
}
/* call one of the game's functions from here: its registers as they were afterwards */
template <class F> uint32_t call(ppu_context* ctx, F f, uint32_t a, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0)
{
    static thread_local ppu_context keep; keep = *ctx;
    ctx->gpr[1] = (ctx->gpr[1] - 0x400) & ~0xFull; vm_write64((uint32_t)ctx->gpr[1], 0);
    ctx->gpr[3] = a; ctx->gpr[4] = b; ctx->gpr[5] = c; ctx->gpr[6] = d;
    f(ctx);
    const uint32_t r = (uint32_t)ctx->gpr[3];
    *ctx = keep;
    return r;
}
void sound(ppu_context* ctx, uint32_t what)
{
    const uint32_t o = vm_read32(SOUNDS); if (!good(o)) return;
    const uint32_t fn = vm_read32(vm_read32(o) + 8);
    call(ctx, [&](ppu_context* c) { c->ctr = vm_read32(fn); ps3_indirect_call(c); }, o, what);
}
/* move the game's focus to another element of the screen, as its own function for the directions does (func_007C4B60) */
bool focus(ppu_context* ctx, const Top& t, uint32_t w)
{
    const uint32_t m = vm_read32(t.screen + 0x3C) + 0x218, old = vm_read32(t.screen + 0x30);
    if (old == w) return true;
    if (!good(m) || vm_read32(m + 8) != old) return false;
    vm_write32(m + 0x18, old); call(ctx, func_0077BB38, old, 0);
    vm_write32(m + 8, w); call(ctx, func_0077BA5C, w, 0, 4);
    return vm_read32(t.screen + 0x30) == w;
}
uint32_t mark(uint32_t w) { uint32_t h = 0; for (uint32_t o = 0xC0; o < 0xFC; o += 4) h = h * 31 + vm_read32(w + o); return h; }
void slide(ppu_context* ctx, const Item& it, float x)
{
    const float lo = rf(it.w + 0xB8), hi = rf(it.w + 0xBC), now = rf(it.w + 0xD8), step = rf(it.w + 0xC0), pad = fminf(it.own.w * .142f, .0438f);
    if (!(hi > lo) || it.own.w <= 2 * pad) return;
    float v = (x - it.own.x - pad) / (it.own.w - 2 * pad); v = lo + (v < 0 ? 0 : v > 1 ? 1 : v) * (hi - lo);
    if (step > 0) v = lo + roundf((v - lo) / step) * step;
    if (fabsf(v - now) > (hi - lo) * 1e-4f) call(ctx, [&](ppu_context* c) { c->fpr[1] = v - now; func_007AEC00(c); }, it.w);
}
void act(ppu_context* ctx, const Top& t)
{
    static uint32_t left, right; static const bool log = getenv("MSA_CURSOR_LOG") != nullptr;
    static uint32_t was; static uint32_t sliding; static bool aimed; bool choose = false;
    if (was != t.screen) { was = t.screen; choose = aimed; aimed = false; left = m_left; right = m_right; m_wheel = 0; sliding = 0; }
    if (!t.n || (!t.screen && t.race)) { m_menu = 0; return; }
    const int64_t now = now_ms(); m_menu = now;
    const float x = m_x, y = m_y;
    const Item* hit = nullptr;
    for (int i = 0; i < t.n; i++) { const Rect& r = t.it[i].r; if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h && (!hit || r.w * r.h <= hit->r.w * hit->r.h)) hit = &t.it[i]; }
    if (!hit) for (int i = 0; i < t.n; i++) { const Rect& r = t.it[i].r; if (x >= r.x - .004f && x < r.x + r.w + .004f && y >= r.y - .007f && y < r.y + r.h + .007f) { hit = &t.it[i]; break; } }     /* the gaps between lines */
    if (log) { static int64_t last; static uint32_t seen; if (now - last > 1000 || seen != t.screen) { last = now; seen = t.screen;
        fprintf(stderr, "[cursor] screen %08X focus %08X %08X, %d things, light stack %d, mouse %.3f %.3f on %d\n", t.screen, t.focus, good(t.focus) ? vm_read32(t.focus) : 0, t.n, (int)vm_read32(0x012FBD10), x, y, hit ? (int)(hit - t.it) : -1);
        for (int i = 0; i < t.n && i < 32; i++) fprintf(stderr, "[cursor]   %d %d:%d,%d %08X %08X %.3f %.3f %.3f %.3f\n", i, t.it[i].kind, t.it[i].a, t.it[i].b, t.it[i].w, t.it[i].vt, t.it[i].r.x, t.it[i].r.y, t.it[i].r.w, t.it[i].r.h); } }
    if (hit) m_hover = now;
    const auto chosen = [&](const Item& i) {            /* the game's highlight is on it */
        if (i.w != t.focus) return false;
        switch (i.kind) {
        case MENU: return (int)vm_read32(i.w + 0xF0) == i.a;
        case GRID: return (int)vm_read32(i.w + 0xE8) == i.a && (int)vm_read32(i.w + 0xEC) == i.b;
        case TABLE: return (int)vm_read32(i.w + 0x130) == i.a && (int)vm_read32(i.w + 0x140) == i.b;
        default: return true;
        } };
    s_over = !hit || (hit->kind == MENU && hit->a < 32 && vm_read32(hit->w + 0xC4) >> hit->a & 1) ? 0 : hit->child ? hit->child : hit->w; s_over_at = now;
    const bool lc = left != m_left, rc = right != m_right;
    left = m_left; right = m_right;
    const int wheel = m_wheel.exchange(0);
    if (!m_held) sliding = 0;
    if (sliding) { for (int i = 0; i < t.n; i++) if (t.it[i].w == sliding) { slide(ctx, t.it[i], x); return; } sliding = 0; }
    if (rc) { press(P_CIRCLE); return; }
    if (hit && hit->kind == HINT) { if (lc) press((uint32_t)hit->a); return; }
    if (!hit && lc) for (int i = 0; i < t.behind; i++) { const Rect& r = t.back[i]; if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) { aimed = true; press(P_CIRCLE); return; } }
    if (!hit && lc && !t.screen && t.n == 1) { press((uint32_t)t.it[0].a); return; }        /* "continue" is all there is to do here */
    if (!hit) { if (wheel) press(wheel > 0 ? P_UP : P_DOWN); return; }
    bool on = false;                                    /* the highlight is where the arrow is */
    const bool list = hit->vt == VT_LIST && hit->kind == ONE, slider = hit->vt == VT_SLIDER && hit->kind == ONE;
    const bool enter = lc && (hit->kind == MENU || hit->kind == ONE || chosen(*hit));
    if (lc || choose || (wheel && (list || slider))) {
        const uint32_t f = hit->w;
        if (focus(ctx, t, f)) switch (hit->kind) {
        case MENU:
            if ((int)vm_read32(f + 0xF0) != hit->a && !(hit->a < 32 && vm_read32(f + 0xC4) >> hit->a & 1)) {
                const int step = (int)vm_read32(f + 0xF0) < hit->a ? 1 : -1;
                for (int i = 0; i < 256 && (int)vm_read32(f + 0xF0) != hit->a; i++) call(ctx, func_007A54B4, f, (uint32_t)step);
                sound(ctx, step > 0 ? 8 : 7);
            }
            on = (int)vm_read32(f + 0xF0) == hit->a; break;
        case GRID: {
            const int dx = hit->a - (int)vm_read32(f + 0xE8), dy = hit->b - (int)vm_read32(f + 0xEC);
            on = (!dx && !dy) || call(ctx, func_0079A0F0, f, 0, (uint32_t)dx, (uint32_t)dy) != 0; break; }
        case TABLE: {
            const int dx = hit->a - (int)vm_read32(f + 0x130), dy = hit->b - (int)vm_read32(f + 0x140);
            on = (!dx && !dy) || call(ctx, func_007BB464, f, (uint32_t)dy, (uint32_t)dx, 0) != 0; break; }
        default: on = true;
            if (f != t.focus) sound(ctx, 8);
        }
    }
    if (lc && on && list) {                             /* the left half goes back, the rest forward; at an end the other way */
        const uint32_t prev = vm_read32(hit->w + 0xFC), next = vm_read32(hit->w + 0x100), before = mark(hit->w);
        const bool back = x < hit->own.x + hit->own.w * .5f;
        call(ctx, func_007A2DE4, hit->w, 0, back ? prev : next);
        if (mark(hit->w) == before) call(ctx, func_007A2DE4, hit->w, 0, back ? next : prev);
    }
    else if (lc && on && slider) { sliding = hit->w; slide(ctx, *hit, x); }
    else if (enter && on) press(P_CROSS);
    if (wheel) press(list || slider ? (wheel > 0 ? P_RIGHT : P_LEFT) : wheel > 0 ? P_UP : P_DOWN);
}
} // namespace

void msa_neon_slider(uint32_t w); void msa_neon_menu(uint32_t w);
extern "C" void __wrap__Z13func_0077C6ACP11ppu_context(ppu_context* ctx)        /* a widget is drawn; its parent's place is on the stack */
{
    if (const uint32_t t = vm_read32((uint32_t)ctx->gpr[3]); t == VT_SLIDER) msa_neon_slider((uint32_t)ctx->gpr[3]); else if (t == VT_MENU) msa_neon_menu((uint32_t)ctx->gpr[3]);
    if (__builtin_expect(s_drawns != 0, 0) && s_n < (int)(sizeof s_seen / sizeof s_seen[0])) {
        const uint32_t w = (uint32_t)ctx->gpr[3], st = vm_read32(XFORMS), own = vm_read32(w + 0x10);
        Rect p = { 0, 0, 1, 1 }; int depth = 0;
        if (good(st)) {
            const uint32_t b = vm_read32(st + 4), e = vm_read32(st + 8);
            if (good(b) && e >= b + 0x24) { depth = (int)((e - b) / 0x24); p = { rf(e - 0x24), rf(e - 0x20), rf(e - 0x1C), rf(e - 0x18) }; }
        }
        Rect r = p;
        if (good(own)) {
            const uint32_t o = own + 0x24;
            const float ow = rf(o + 8) * rf(o + 0x18), oh = rf(o + 0xC) * rf(o + 0x1C);
            r = { p.x + p.w * (rf(o) - rf(o + 0x10) * ow), p.y + p.h * (rf(o + 4) - rf(o + 0x14) * oh), p.w * ow, p.h * oh };
        }
        s_seen[s_n++] = { w, vm_read32(w), depth, r };
    }
    grown_back();
    if (__builtin_expect(s_over_at != 0, 0)) { const uint32_t w = (uint32_t)ctx->gpr[3]; if (vm_read32(w) == VT_MENU) brighten(w); grow(w); }
    __real__Z13func_0077C6ACP11ppu_context(ctx);
}
extern "C" void __wrap__Z13func_00785228P11ppu_context(ppu_context* ctx)        /* a screen is drawn */
{
    grown_back();
    if (!in_use()) { s_drawns = 0; __real__Z13func_00785228P11ppu_context(ctx); grown_back(); return; }
    const uint32_t screen = (uint32_t)ctx->gpr[3];
    bool again = s_drawns >= 32;
    for (int i = 0; i < s_drawns; i++) again |= s_drawn[i] == screen;
    if (again) { s_top = s_next; s_next.screen = s_next.focus = 0; s_next.n = s_next.behind = 0; s_next.race = false; s_drawns = 0; act(ctx, s_top); }
    s_drawn[s_drawns++] = screen; s_n = 0;
    __real__Z13func_00785228P11ppu_context(ctx);
    grown_back();
    collect(screen);
}

static void place(float x, float y, bool by_hand) { if (x != m_x || y != m_y) { m_x = x; m_y = y; m_moves++; } if (by_hand) { m_moved = now_ms(); m_pad = false; } }
/* MSA_CURSOR_FILE: a mouse for tests without a window, "x y left right wheel", the last three counted up */
static void test_mouse()
{
    static const char* file = getenv("MSA_CURSOR_FILE"); static int skip;
    if (!file || skip++ & 7) return;
    if (FILE* f = fopen(file, "r")) {
        static unsigned l0, r0; static int w0; float x, y; unsigned l, r; int w;
        if (fscanf(f, "%f %f %u %u %d", &x, &y, &l, &r, &w) == 5) { place(x, y, true); if (l != l0) m_left++; if (r != r0) m_right++; m_wheel += w - w0; l0 = l; r0 = r; w0 = w; }
        fclose(f);
    }
}
/* ---- the pad asks: what to press now (bits P_*); *mouse: the mouse's buttons are the menu's, not the car's */
extern "C" uint32_t msa_cursor_pad(int* mouse)
{
    static uint32_t held; static int64_t until, free_at;
    if (enabled()) test_mouse();
    const int64_t now = now_ms();
    if (mouse) *mouse = now - m_menu.load() < 250;
    if (held) { if (now < until) return held; held = 0; free_at = now + 60; }
    if (now >= free_at && q_out.load() != q_in.load()) { held = q_word[q_out.load() & 15]; q_out++; until = now + 70; return held; }
    return 0;
}
extern "C" void msa_cursor_pad_used(void) { m_pad = true; }

/* ---- the window: an arrow of our own, light, and yellow over something that can be chosen */
static SDL_Cursor* arrow(int size, bool hot)
{
    static const float px[7] = { 0, 0, .235f, .39f, .53f, .375f, .70f }, py[7] = { 0, .97f, .755f, 1.10f, 1.035f, .70f, .68f };
    const int n = size * 5 / 4 + 4; SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, n, n, 32, SDL_PIXELFORMAT_ARGB8888); if (!s) return nullptr;
    const float k = (float)size, edge = k * .055f + .6f;
    for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
        const float fx = (float)x - 1.5f, fy = (float)y - 1.5f; bool in = false; float best = 1e9f;
        for (int i = 0, j = 6; i < 7; j = i++) {
            const float ax = px[j] * k, ay = py[j] * k, bx = px[i] * k, by = py[i] * k;
            if ((ay > fy) != (by > fy) && fx < (bx - ax) * (fy - ay) / (by - ay) + ax) in = !in;
            float t = ((fx - ax) * (bx - ax) + (fy - ay) * (by - ay)) / ((bx - ax) * (bx - ax) + (by - ay) * (by - ay)); t = t < 0 ? 0 : t > 1 ? 1 : t;
            const float d = hypotf(fx - ax - t * (bx - ax), fy - ay - t * (by - ay)); if (d < best) best = d;
        }
        const float d = in ? best : -best;              /* inside is positive */
        float a = d + edge * .5f + .5f, c = d - edge * .5f + .5f; a = a < 0 ? 0 : a > 1 ? 1 : a; c = c < 0 ? 0 : c > 1 ? 1 : c;
        const uint32_t R = (uint32_t)((hot ? 255 : 244) * c), G = (uint32_t)((hot ? 205 : 244) * c), B = (uint32_t)((hot ? 0 : 240) * c);
        ((uint32_t*)((uint8_t*)s->pixels + y * s->pitch))[x] = (uint32_t)(a * 255) << 24 | R << 16 | G << 8 | B;
    }
    SDL_Cursor* c = SDL_CreateColorCursor(s, 1, 1); SDL_FreeSurface(s); return c;
}
extern "C" int msa_osk_active(void); extern "C" int msa_osk_pointer(void);      /* osk.cpp: the window for typing text */
/* every event of the window, and once more a frame with none; pw x ph is the picture's shape */
extern "C" void msa_cursor_window(SDL_Window* win, unsigned pw, unsigned ph, const SDL_Event* e)
{
    if (!enabled() || !win) return;
    if (e) {
        if (e->type == SDL_MOUSEMOTION) {
            int w = 0, h = 0; SDL_GetWindowSize(win, &w, &h); if (w < 1 || h < 1 || !pw || !ph) return;
            float vw = (float)w, vh = (float)h; const float a = (float)pw / (float)ph;
            if (vw > vh * a) vw = vh * a; else vh = vw / a;
            static const float wide = (float)rsx_vk_wide();              /* the menus stand in the middle 16:9 of a wide picture */
            place((((float)e->motion.x - ((float)w - vw) * .5f) / vw - .5f) * wide + .5f, ((float)e->motion.y - ((float)h - vh) * .5f) / vh, true);
        }
        else if (e->type == SDL_MOUSEBUTTONDOWN) { m_moved = now_ms(); if (e->button.button == SDL_BUTTON_LEFT) { m_left++; m_held = true; } else if (e->button.button == SDL_BUTTON_RIGHT) m_right++; }
        else if (e->type == SDL_MOUSEBUTTONUP) { if (e->button.button == SDL_BUTTON_LEFT) m_held = false; }
        else if (e->type == SDL_MOUSEWHEEL && e->wheel.y) { m_moved = now_ms(); m_wheel += e->wheel.y > 0 ? 1 : -1; }
        return;
    }
    static SDL_Cursor *plain, *hot; static int made, shown = -1, look = -1;
    int w = 0, h = 0; SDL_GetWindowSize(win, &w, &h);
    const int size = h < 600 ? 20 : h / 36;
    if (made != size) { if (plain) SDL_FreeCursor(plain); if (hot) SDL_FreeCursor(hot); plain = arrow(size, false); hot = arrow(size, true); made = size; look = -1; }
    const int64_t now = now_ms();
    const bool osk = msa_osk_active();
    const int show = osk ? msa_osk_pointer() : now - m_menu.load() < 400 && now - m_moved.load() < 20000 && !m_pad.load(), over = !osk && now - m_hover.load() < 100;
    if (show && look != over && plain && hot) { SDL_SetCursor(over ? hot : plain); look = over; }
    if (show != shown) { SDL_ShowCursor(show ? SDL_ENABLE : SDL_DISABLE); shown = show; }
}
#endif
