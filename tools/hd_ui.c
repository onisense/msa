/* hd_ui LIST OUT [THREADS] : larger, sharper copies of the game's menu pictures for PS3RECOMP_HD_TEXTURES (rsx_hd_ui.inc).
 * LIST (written by hd_ui.py): records of u32 w, h, kind (1 DXT1, 2 DXT3, 3 DXT5), levels, bytes, then the bytes as the game holds them.
 * Of all pictures that shrink back to the one the game has, the one with the shortest, cleanest outlines (total variation over all
 * four channels, primal-dual steps after Chambolle and Pock), worked out at twice the size wanted and halved, so edges stay
 * smooth. The game's pictures were cut out without soft edges, so their outlines are stairs: mostly it is the slightly blurred
 * original that has to come out, which leaves a stair no say, and a line straight or round is the shortest that fits. What that takes
 * from thin lines is given back on the way (Bregman), and the faint rest, the grain of paper and metal, at the end.
 * Photographs have their soft shades left alone.
 *
 * With a drawing network (Real-ESRGAN, run by hd_ui.py) the outlines come from there instead:
 *   hd_ui sheets LIST DIR           puts the pictures of LIST side by side on sheets, DIR/c/N.png colours and DIR/a/N.png what is see-through
 *   hd_ui LIST OUT THREADS DIR      takes them back, enlarged, from DIR/c/N.raw and DIR/a/N.raw (a PNG's rows, unpacked, after u32 w, h),
 *                                   and moves them until they shrink to the game's own picture again */
/* cc -O3 -march=native -ffast-math -fopenmp -o hd_ui hd_ui.c -lm */
#include <math.h>
#include <omp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef float v4 __attribute__((vector_size(16)));
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef struct { u64 hash; u16 w, h, W, H; u32 levels, bytes; u64 at; } entry;
typedef struct { u32 w, h, kind, levels, bytes; const u8* data; u8* out; entry e; int skip; int on[2], x[2], y[2]; u8* flat; } pic;
static inline int cl(int x, int n) { return x < 0 ? 0 : x >= n ? n - 1 : x; }
#define NEW(m) (v4*)aligned_alloc(16, (size_t)(m) * sizeof(v4))

/* eng_texture_content_hash of rsx_draw_engine.c */
static u64 hash_of(const u8* p, u32 n)
{
    const u64 k = 1099511628211ull; u64 h = 1469598103934665603ull; u32 i = 0;
    if (n >= 512) { u64 l[16]; for (int j = 0; j < 16; j++) l[j] = h + j;
        for (; i + 128 <= n; i += 128) for (int j = 0; j < 16; j++) { u64 x; memcpy(&x, p + i + j * 8, 8); l[j] = (l[j] ^ x) * k; }
        for (int j = 0; j < 16; j++) h = (h ^ l[j]) * k; }
    for (; i + 8 <= n; i += 8) { u64 x; memcpy(&x, p + i, 8); h = (h ^ x) * k; }
    for (; i < n; i++) h = (h ^ p[i]) * k;
    return h;
}
static void unpack(const pic* p, u8* o)
{
    const u32 step = p->kind == 1 ? 8 : 16, bw = (p->w + 3) / 4;
    for (u32 y = 0; y < p->h; y++) for (u32 x = 0; x < p->w; x++) {
        const u8* b = p->data + (size_t)(y / 4 * bw + x / 4) * step; const int t = (y & 3) * 4 + (x & 3); int a = 255;
        if (p->kind == 2) { a = (b[t >> 1] >> (t & 1 ? 4 : 0) & 15) * 17; b += 8; }
        else if (step == 16) { u64 q = 0; memcpy(&q, b + 2, 6); const int i = q >> (3 * t) & 7, m = b[0], n = b[1];
            a = i == 0 ? m : i == 1 ? n : m > n ? ((8 - i) * m + (i - 1) * n) / 7 : i == 6 ? 0 : i == 7 ? 255 : ((6 - i) * m + (i - 1) * n) / 5; b += 8; }
        const int c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8, i = b[4 + (t >> 2)] >> (2 * (t & 3)) & 3, four = step == 16 || c0 > c1;
        const int s[2][3] = { { (c0 >> 11) * 255 / 31, (c0 >> 5 & 63) * 255 / 63, (c0 & 31) * 255 / 31 }, { (c1 >> 11) * 255 / 31, (c1 >> 5 & 63) * 255 / 63, (c1 & 31) * 255 / 31 } };
        u8* d = o + 4 * ((size_t)y * p->w + x);
        for (int k = 0; k < 3; k++) d[k] = i < 2 ? s[i][k] : four ? (i == 2 ? 2 * s[0][k] + s[1][k] : s[0][k] + 2 * s[1][k]) / 3 : i == 2 ? (s[0][k] + s[1][k]) / 2 : 0;
        d[3] = !four && i == 3 ? 0 : a; }
}
typedef struct { int K, w, h, W, H; float g[8]; } lens;                    /* what a small pixel sees of the large ones */
static void down(const lens* z, const v4* u, v4* t, v4* o)
{
    for (int y = 0; y < z->H; y++) for (int x = 0; x < z->w; x++) { v4 s = { 0 }; for (int k = 0; k < z->K + 2; k++) s += z->g[k] * u[(size_t)y * z->W + cl(x * z->K - 1 + k, z->W)]; t[(size_t)y * z->w + x] = s; }
    for (int y = 0; y < z->h; y++) { v4* d = o + (size_t)y * z->w; memset(d, 0, z->w * sizeof *d);
        for (int k = 0; k < z->K + 2; k++) { const v4* s = t + (size_t)cl(y * z->K - 1 + k, z->H) * z->w; for (int x = 0; x < z->w; x++) d[x] += z->g[k] * s[x]; } }
}
static void up(const lens* z, const v4* q, v4* t, v4* o)                   /* the transpose, added */
{
    memset(t, 0, (size_t)z->w * z->H * sizeof *t);
    for (int y = 0; y < z->h; y++) for (int k = 0; k < z->K + 2; k++) { v4* d = t + (size_t)cl(y * z->K - 1 + k, z->H) * z->w; for (int x = 0; x < z->w; x++) d[x] += z->g[k] * q[(size_t)y * z->w + x]; }
    for (int y = 0; y < z->H; y++) for (int x = 0; x < z->w; x++) for (int k = 0; k < z->K + 2; k++) o[(size_t)y * z->W + cl(x * z->K - 1 + k, z->W)] += z->g[k] * t[(size_t)y * z->w + x];
}
static void widen(const lens* z, const v4* s, v4* o)                       /* linear: only where the work starts from */
{
    for (int y = 0; y < z->H; y++) for (int x = 0; x < z->W; x++) { const float fx = (x + .5f) / z->K - .5f, fy = (y + .5f) / z->K - .5f; const int a = (int)floorf(fx), b = (int)floorf(fy); const float p = fx - a, q = fy - b;
        const v4 *m = s + (size_t)cl(b, z->h) * z->w, *n = s + (size_t)cl(b + 1, z->h) * z->w; const int c = cl(a, z->w), d = cl(a + 1, z->w);
        o[(size_t)y * z->W + x] = (1 - q) * ((1 - p) * m[c] + p * m[d]) + q * ((1 - p) * n[c] + p * n[d]); }
}
#define HATCH .25f
static void soften(int w, int h, const v4* i, v4* t, v4* o)                /* its own transpose */
{
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) t[y * w + x] = .25f * (i[y * w + cl(x - 1, w)] + i[y * w + cl(x + 1, w)]) + .5f * i[y * w + x];
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) o[y * w + x] = .25f * (t[cl(y - 1, h) * w + x] + t[cl(y + 1, h) * w + x]) + .5f * t[y * w + x];
}
/* 0..1: how much of a pixel's surroundings is hatching, thin bright lines next to thin dark ones. There the original is followed closely:
 * smoothing would run the lines together. A single thin line, or an edge with its stairs, has no such pairs and gives 0. */
static float* hatching(int w, int h, const v4* s)
{
    const size_t n = (size_t)w * h; float *v = calloc(n, 4), *hi = calloc(n, 4), *lo = calloc(n, 4), *m = calloc(n, 4);
    static const int D[4][2] = { { 1, 0 }, { 0, 1 }, { 1, 1 }, { 1, -1 } };
    for (size_t i = 0; i < n; i++) v[i] = .3f * s[i][0] + .5f * s[i][1] + .2f * s[i][2] + .3f * s[i][3];
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) for (int d = 0; d < 4; d++) {
        const float c = v[y * w + x], a = v[cl(y + D[d][1], h) * w + cl(x + D[d][0], w)], b = v[cl(y - D[d][1], h) * w + cl(x - D[d][0], w)];
        const float up = c - fmaxf(a, b), down = fminf(a, b) - c; float *H = &hi[y * w + x], *L = &lo[y * w + x];
        *H = fmaxf(*H, up); *L = fmaxf(*L, down);
    }
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        float a = 0, b = 0;
        for (int j = -2; j <= 2; j++) for (int i = -2; i <= 2; i++) { const size_t at = cl(y + j, h) * (size_t)w + cl(x + i, w); a += fminf(hi[at], .3f); b += fminf(lo[at], .3f); }
        const float t = fminf(1, fmaxf(0, (fminf(a, b) - HATCH) / HATCH)); m[y * w + x] = t * t * (3 - 2 * t);
    }
    free(v); free(hi); free(lo); return m;
}
static inline v4 cap(v4 v, v4 top) { for (int z = 0; z < 4; z++) v[z] = v[z] < 0 ? 0 : v[z] > top[z] ? top[z] : v[z]; return v; }

static void solve(const u8* in, int w, int h, int F, int K0, int photo, u8* out)
{
    lens z = { K0, w, h, 0, 0, { 0 } }; const int K = z.K; z.W = w * K; z.H = h * K;
    const float e = .35f; z.g[0] = z.g[K + 1] = e / (K + 2 * e); for (int k = 1; k <= K; k++) z.g[k] = 1 / (K + 2 * e);
    const size_t n = (size_t)w * h, N = (size_t)z.W * z.H; const int W = z.W, H = z.H;
    v4 *s = NEW(n), *u = NEW(N), *b = NEW(N), *t = NEW((size_t)w * H), *d = NEW(n);
    for (size_t i = 0; i < n; i++) { const float A = in[4 * i + 3] / 255.f; s[i] = (v4){ in[4 * i] / 255.f * A, in[4 * i + 1] / 255.f * A, in[4 * i + 2] / 255.f * A, A }; }
    /* dark and pale pictures are treated like bright ones: everything is measured by the contrast there is */
    v4 lo = s[0], hi = s[0]; for (size_t i = 0; i < n; i++) for (int c = 0; c < 4; c++) { if (s[i][c] < lo[c]) lo[c] = s[i][c]; if (s[i][c] > hi[c]) hi[c] = s[i][c]; }
    float span = .04f; for (int c = 0; c < 4; c++) span = fmaxf(span, hi[c] - lo[c]);
    const v4 top = hi / span; for (size_t i = 0; i < n; i++) s[i] /= span;
    widen(&z, s, u);
    {
        const int steps = 120; const float lam = 60.f / K, exact = 4.f / K, close = 150.f / K, hub = photo ? .04f : .01f, dk = K, tau = .08f, sig = 1 / (9 * tau);
        v4 *px = NEW(N), *py = NEW(N), *q = NEW(n), *q2 = NEW(n), *r = NEW(N), *e1 = NEW(n), *e2 = NEW(n), *was = NEW(n); memcpy(was, s, n * sizeof *s); float* tight = hatching(w, h, s); for (size_t i = 0; i < n; i++) tight[i] = 1 / (exact + (close - exact) * tight[i]); memcpy(b, u, N * sizeof *u);
        memset(px, 0, N * sizeof *u); memset(py, 0, N * sizeof *u); memset(q, 0, n * sizeof *u); memset(q2, 0, n * sizeof *u);
        const float o1 = 1 / (1 + sig * hub), o2 = 1 / (1 + sig / lam); const v4 none = { 0 };
        for (int k = 0; k < steps; k++) {
            if (k && k % (steps / 3) == 0) { down(&z, u, t, d); for (size_t i = 0; i < n; i++) d[i] = was[i] - d[i];
                soften(w, h, d, e1, e2); soften(w, h, e2, e1, d); for (size_t i = 0; i < n; i++) s[i] += d[i]; }
            for (int y = 0; y < H; y++) { const v4* c = b + (size_t)y * W; v4 *X = px + (size_t)y * W, *Y = py + (size_t)y * W; const int more = y + 1 < H;
                for (int x = 0; x < W; x++) { v4 gx = (X[x] + sig * (x + 1 < W ? c[x + 1] - c[x] : none)) * o1, gy = (Y[x] + sig * (more ? c[x + W] - c[x] : none)) * o1;
                    const v4 m = gx * gx + gy * gy; const float l = m[0] + m[1] + m[2] + m[3]; if (l > 1) { const float j = 1 / sqrtf(l); gx *= j; gy *= j; } X[x] = gx; Y[x] = gy; } }
            down(&z, b, t, d); for (size_t i = 0; i < n; i++) { d[i] -= s[i]; q2[i] = (q2[i] + sig * dk * d[i]) / (1 + sig * tight[i]); }
            soften(w, h, d, e1, e2); for (size_t i = 0; i < n; i++) q[i] = (q[i] + sig * dk * e2[i]) * o2;
            soften(w, h, q, e1, e2); for (size_t i = 0; i < n; i++) e2[i] += q2[i];
            memset(r, 0, N * sizeof *r); up(&z, e2, t, r);
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { const size_t i = (size_t)y * W + x;
                const v4 div = (x + 1 < W ? px[i] : none) - (x ? px[i - 1] : none) + (y + 1 < H ? py[i] : none) - (y ? py[i - W] : none);
                const v4 v = cap(u[i] + tau * (div - dk * r[i]), top); b[i] = 2 * v - u[i]; u[i] = v; } }
        down(&z, u, t, d); for (size_t i = 0; i < n; i++) { const v4 v = was[i] - d[i]; e2[i] = v * expf(-(v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3]) * 44); }
        widen(&z, e2, r); for (size_t i = 0; i < N; i++) u[i] = cap(u[i] + r[i], top);
        free(px); free(py); free(q); free(q2); free(r); free(e1); free(e2); free(was); free(tight); }
    const int g = K / F, Wo = w * F, Ho = h * F;
    for (int y = 0; y < Ho; y++) for (int x = 0; x < Wo; x++) { v4 m = { 0 }; 
        if (g > 1) { for (int j = 0; j < g; j++) for (int i = 0; i < g; i++) m += u[(size_t)(y * g + j) * W + x * g + i]; }
        else { static const float soft[3] = { .22f, .56f, .22f }; for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) m += soft[j] * soft[i] * u[(size_t)cl(y + j - 1, H) * W + cl(x + i - 1, W)]; }
        m *= span / (float)(g * g); const float A = m[3]; u8* to = out + 4 * ((size_t)y * Wo + x); const u8* was = in + 4 * ((size_t)(y / F) * w + x / F);
        for (int c = 0; c < 3; c++) { const float v = A > .02f ? m[c] / A * 255 : was[c]; to[c] = v >= 255 ? 255 : (u8)(v + .5f); } to[3] = (u8)(A * 255 + .5f); }
    free(s); free(u); free(b); free(t); free(d);
}
/* The same in tiles that stay in the processor's own cache (from memory it took five times as long); what lies 8 pixels away has no
 * say any more. The largest pictures are worked out at the size wanted, and the steps at their edges are smoothed after. */
static void enlarge(const u8* in, int w, int h, int F, int photo, u8* out)
{
    const int K = (size_t)w * h > 20000 ? F : 2 * F, core = K <= 2 ? 64 : K <= 4 ? 48 : 32, rim = 8, most = core + 2 * rim;
    u8 *a = malloc((size_t)most * most * 4), *b = malloc((size_t)most * most * F * F * 4);
    for (int y = 0; y < h; y += core) for (int x = 0; x < w; x += core) {
        const int l = x < rim ? 0 : x - rim, t = y < rim ? 0 : y - rim, r = x + core + rim > w ? w : x + core + rim, d = y + core + rim > h ? h : y + core + rim, tw = r - l, cw = (x + core > w ? w - x : core) * F;
        for (int j = t; j < d; j++) memcpy(a + (size_t)(j - t) * tw * 4, in + 4 * ((size_t)j * w + l), (size_t)tw * 4);
        solve(a, tw, d - t, F, K, photo, b);
        for (int j = 0; j < (y + core > h ? h - y : core) * F; j++) memcpy(out + 4 * ((size_t)(y * F + j) * w * F + x * F), b + 4 * ((size_t)((y - t) * F + j) * tw * F + (x - l) * F), (size_t)cw * 4);
    }
    free(a); free(b);
}
/* one DXT5 block: ends along the main direction of the colours that can be seen, then moved to fit twice */
static void block(const u8 px[16][4], u8* o)
{
    int lo = 255, hi = 0; for (int i = 0; i < 16; i++) { if (px[i][3] < lo) lo = px[i][3]; if (px[i][3] > hi) hi = px[i][3]; }
    u64 q = 0; if (hi > lo) for (int i = 0; i < 16; i++) { const int k = ((hi - px[i][3]) * 14 / (hi - lo) + 1) >> 1; q |= (u64)(k == 0 ? 0 : k == 7 ? 1 : k + 1) << (3 * i); }
    o[0] = hi; o[1] = lo; memcpy(o + 2, &q, 6); o += 8;
    float w[16], m[3] = { 0 }, sum = 0; for (int i = 0; i < 16; i++) { w[i] = px[i][3] + 1.f; sum += w[i]; for (int c = 0; c < 3; c++) m[c] += w[i] * px[i][c]; } for (int c = 0; c < 3; c++) m[c] /= sum;
    float C[3][3] = { { 0 } }, d[3] = { 1, 1.1f, .9f }; for (int i = 0; i < 16; i++) for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) C[a][b] += w[i] * (px[i][a] - m[a]) * (px[i][b] - m[b]);
    for (int k = 0; k < 8; k++) { float v[3]; for (int a = 0; a < 3; a++) v[a] = C[a][0] * d[0] + C[a][1] * d[1] + C[a][2] * d[2]; const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (l < 1e-6f) break; for (int a = 0; a < 3; a++) d[a] = v[a] / l; }
    float a = 1e9f, b = -1e9f; for (int i = 0; i < 16; i++) { const float t = (px[i][0] - m[0]) * d[0] + (px[i][1] - m[1]) * d[1] + (px[i][2] - m[2]) * d[2]; if (t < a) a = t; if (t > b) b = t; }
    float E[2][3]; for (int c = 0; c < 3; c++) { E[0][c] = m[c] + d[c] * b; E[1][c] = m[c] + d[c] * a; }
    float best = 1e30f; u8 keep[8] = { 0 };
    for (int pass = 0; pass < 3; pass++) {
        u32 v[2]; float P[4][3]; static const int top[3] = { 31, 63, 31 };
        for (int k = 0; k < 2; k++) { int r[3]; for (int c = 0; c < 3; c++) { const float x = E[k][c] < 0 ? 0 : E[k][c] > 255 ? 255 : E[k][c]; r[c] = (int)(x * top[c] / 255 + .5f); P[k][c] = r[c] * 255.f / top[c]; } v[k] = r[0] << 11 | r[1] << 5 | r[2]; }
        for (int c = 0; c < 3; c++) { P[2][c] = (2 * P[0][c] + P[1][c]) / 3; P[3][c] = (P[0][c] + 2 * P[1][c]) / 3; }
        u32 bits = 0; float err = 0, aa = 0, ab = 0, bb = 0, x[2][3] = { { 0 } };
        for (int i = 0; i < 16; i++) { int k = 0; float e = 1e30f; for (int j = 0; j < 4; j++) { float g = 0; for (int c = 0; c < 3; c++) g += (px[i][c] - P[j][c]) * (px[i][c] - P[j][c]); if (g < e) { e = g; k = j; } }
            bits |= (u32)k << (2 * i); err += w[i] * e; const float f = k == 0 ? 1 : k == 1 ? 0 : k == 2 ? 2 / 3.f : 1 / 3.f; aa += w[i] * f * f; ab += w[i] * f * (1 - f); bb += w[i] * (1 - f) * (1 - f);
            for (int c = 0; c < 3; c++) { x[0][c] += w[i] * f * px[i][c]; x[1][c] += w[i] * (1 - f) * px[i][c]; } }
        if (err < best) { best = err; keep[0] = v[0]; keep[1] = v[0] >> 8; keep[2] = v[1]; keep[3] = v[1] >> 8; memcpy(keep + 4, &bits, 4); }
        const float det = aa * bb - ab * ab; if (det < 1e-3f * sum || err < 1) break;
        for (int c = 0; c < 3; c++) { E[0][c] = (x[0][c] * bb - x[1][c] * ab) / det; E[1][c] = (x[1][c] * aa - x[0][c] * ab) / det; } }
    memcpy(o, keep, 8);
}
/* Sheets for the network. A rim of the picture's own edge keeps neighbours from showing through. */
enum { RIM = 12, WIDE = 2080 };
typedef struct { int w, h, W, H; u8 *px, *big; } sheet;
static sheet* s_sheets[2]; static int s_count[2];
static const pic* s_all;
static int taller(const void* a, const void* b) { const pic *x = s_all + *(const int*)a, *y = s_all + *(const int*)b; return x->h != y->h ? (int)y->h - (int)x->h : *(const int*)a - *(const int*)b; }
/* Every picture unpacked: colours grown outwards under what cannot be seen, or the network draws an outline there. */
static void flatten(pic* p)
{
    const int w = p->w, h = p->h; const size_t n = (size_t)w * h; u8 *o = p->flat = malloc(n * 4), *got = calloc(n, 1); int* q = malloc(n * sizeof *q); size_t e = 0; unpack(p, o);
    int same = 1; for (size_t i = 0; i < n; i++) { if (o[4 * i + 3] > 12) got[i] = 1, q[e++] = i; if (o[4 * i + 3] != o[3]) same = 0; }
    for (size_t i = 0; i < e; i++) for (int k = 0; k < 4; k++) { const int x = q[i] % w + (k == 0) - (k == 1), y = q[i] / w + (k == 2) - (k == 3); if (x < 0 || y < 0 || x >= w || y >= h) continue;
        const size_t t = (size_t)y * w + x; if (!got[t]) { got[t] = 1; memcpy(o + 4 * t, o + 4 * (size_t)q[i], 3); q[e++] = t; } }
    p->on[0] = 0; p->on[1] = same ? -1 : 0; free(got); free(q);
}
static void lay_out(pic* p, int n)
{
#pragma omp parallel for schedule(dynamic, 1)
    for (int i = 0; i < n; i++) flatten(&p[i]);
    int* o = malloc(n * sizeof *o); s_all = p;
    for (int k = 0; k < 2; k++) {
        int m = 0; for (int i = 0; i < n; i++) if (p[i].on[k] >= 0) o[m++] = i;
        qsort(o, m, sizeof *o, taller); sheet* s = NULL; int c = 0, x = 0, y = 0, row = 0, high = 0;
        for (int i = 0; i < m; i++) { pic* q = p + o[i]; const int w = q->w + 2 * RIM, h = q->h + 2 * RIM;
            if (c && x + w > WIDE) { x = 0; y += row; row = 0; }
            if (!c || y + h > high) { s = realloc(s, (c + 1) * sizeof *s); high = h > 1100 ? h : 1100; s[c++] = (sheet){ 0 }; x = y = row = 0; }
            q->on[k] = c - 1; q->x[k] = x + RIM; q->y[k] = y + RIM; x += w; if (h > row) row = h; if (x > s[c - 1].w) s[c - 1].w = x; if (y + h > s[c - 1].h) s[c - 1].h = y + h; }
        s_sheets[k] = s; s_count[k] = c;
    }
    free(o);
}
static u32 s_crc[256];
static void chunk(FILE* f, const char* name, const u8* d, u32 n)
{
    const u8 l[4] = { n >> 24, n >> 16, n >> 8, n }; fwrite(l, 4, 1, f); fwrite(name, 4, 1, f); fwrite(d, 1, n, f); u32 c = ~0u;
    for (int i = 0; i < 4; i++) c = s_crc[(c ^ name[i]) & 255] ^ c >> 8;
    for (u32 i = 0; i < n; i++) c = s_crc[(c ^ d[i]) & 255] ^ c >> 8;
    c = ~c; const u8 e[4] = { c >> 24, c >> 16, c >> 8, c }; fwrite(e, 4, 1, f);
}
static int write_png(const char* path, const u8* px, int w, int h)         /* RGB, not packed */
{
    FILE* f = fopen(path, "wb"); if (!f) return 1; fwrite("\x89PNG\r\n\x1a\n", 8, 1, f);
    const u8 head[13] = { w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h, 8, 2 }; chunk(f, "IHDR", head, 13);
    const size_t row = 1 + (size_t)w * 3, n = row * h; u8 *raw = malloc(n), *z = malloc(n + n / 65535 * 5 + 32), *o = z; u32 a = 1, b = 0;
    for (int y = 0; y < h; y++) { raw[row * y] = 0; memcpy(raw + row * y + 1, px + (row - 1) * y, row - 1); }
    for (size_t i = 0; i < n; i++) { a += raw[i]; if (a >= 65521) a -= 65521; b += a; if (b >= 65521) b -= 65521; }
    *o++ = 0x78; *o++ = 1; for (size_t i = 0; i < n; i += 65535) { const u32 l = n - i < 65535 ? n - i : 65535; *o++ = i + l == n; *o++ = l; *o++ = l >> 8; *o++ = ~l; *o++ = ~l >> 8; memcpy(o, raw + i, l); o += l; }
    *o++ = b >> 8; *o++ = b; *o++ = a >> 8; *o++ = a; chunk(f, "IDAT", z, o - z); chunk(f, "IEND", z, 0); free(raw); free(z); return fclose(f);
}
static int write_sheets(pic* p, int n, const char* dir)
{
    for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1; s_crc[i] = c; }
    int bad = 0;
    for (int k = 0; k < 2; k++)
#pragma omp parallel for schedule(dynamic, 1) reduction(+ : bad)
        for (int c = 0; c < s_count[k]; c++) { sheet* s = &s_sheets[k][c]; u8* px = calloc((size_t)s->w * s->h, 3);
            for (int i = 0; i < n; i++) if (p[i].on[k] == c) { const pic* q = p + i;
                for (int y = -RIM; y < (int)q->h + RIM; y++) for (int x = -RIM; x < (int)q->w + RIM; x++) { const u8* f = q->flat + 4 * ((size_t)cl(y, q->h) * q->w + cl(x, q->w)); u8* t = px + 3 * ((size_t)(q->y[k] + y) * s->w + q->x[k] + x);
                    if (k) t[0] = t[1] = t[2] = f[3]; else memcpy(t, f, 3); } }
            char path[4096]; snprintf(path, sizeof path, "%s/%c/%d.png", dir, "ca"[k], c); bad += write_png(path, px, s->w, s->h); free(px); }
    return bad;
}
static int read_sheets(const char* dir)
{
    int bad = 0;
    for (int k = 0; k < 2; k++)
#pragma omp parallel for schedule(dynamic, 1) reduction(+ : bad)
        for (int c = 0; c < s_count[k]; c++) { sheet* s = &s_sheets[k][c]; char path[4096]; snprintf(path, sizeof path, "%s/%c/%d.raw", dir, "ca"[k], c); FILE* f = fopen(path, "rb"); u32 z[2];
            if (!f || fread(z, 8, 1, f) != 1 || z[0] % s->w || z[1] % s->h || z[0] / s->w != z[1] / s->h || (z[0] / s->w) & 1) { bad++; if (f) fclose(f); continue; }
            s->W = z[0]; s->H = z[1]; const size_t row = (size_t)s->W * 3; s->big = malloc(row * s->H); u8 how;
            for (int y = 0; y < s->H; y++) { u8 *d = s->big + row * y, *u = y ? d - row : NULL; if (fread(&how, 1, 1, f) != 1 || fread(d, 1, row, f) != row) { bad++; break; }
                if (how == 1) for (size_t i = 3; i < row; i++) d[i] += d[i - 3];
                else if (how == 2) { if (u) for (size_t i = 0; i < row; i++) d[i] += u[i]; }
                else if (how == 3) for (size_t i = 0; i < row; i++) d[i] += ((i > 2 ? d[i - 3] : 0) + (u ? u[i] : 0)) >> 1;
                else if (how == 4) for (size_t i = 0; i < row; i++) { const int a = i > 2 ? d[i - 3] : 0, b = u ? u[i] : 0, e = i > 2 && u ? u[i - 3] : 0, q = a + b - e, A = abs(q - a), B = abs(q - b), C = abs(q - e); d[i] += A <= B && A <= C ? a : B <= C ? b : e; } }
            fclose(f); }
    return bad;
}
/* A picture off its sheets at twice the size; twice moved so that four of its pixels give the game's one again. */
static void fetch(const pic* p, u8* out)
{
    const int w = p->w, h = p->h, W = 2 * w, H = 2 * h; const size_t n = (size_t)w * h; float *u = malloc(n * 16 * 4), *d = malloc(n * 4 * 4);
    for (int k = 0; k < 2; k++) {
        if (p->on[k] < 0) { for (size_t i = 0; i < n * 4; i++) u[4 * i + 3] = p->flat[3]; continue; }
        const sheet* s = &s_sheets[k][p->on[k]]; const int g = s->W / s->w / 2;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) for (int c = k ? 3 : 0; c < (k ? 4 : 3); c++) { u32 a = 0;
            for (int j = 0; j < g; j++) for (int i = 0; i < g; i++) a += s->big[3 * ((size_t)(p->y[k] * 2 * g + y * g + j) * s->W + p->x[k] * 2 * g + x * g + i) + (k ? 1 : c)];
            u[4 * ((size_t)y * W + x) + c] = (float)a / (g * g); }
    }
    for (int turn = 0; turn < 2; turn++) {
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) for (int c = 0; c < 4; c++) { const float* q = u + 4 * ((size_t)2 * y * W + 2 * x) + c; d[4 * ((size_t)y * w + x) + c] = .7f * (p->flat[4 * ((size_t)y * w + x) + c] - .25f * (q[0] + q[4] + q[4 * W] + q[4 * W + 4])); }
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { const int X = cl(x / 2 + (x & 1 ? 1 : -1), w), Y = cl(y / 2 + (y & 1 ? 1 : -1), h);
            const float *a = d + 4 * ((size_t)(y / 2) * w + x / 2), *b = d + 4 * ((size_t)(y / 2) * w + X), *e = d + 4 * ((size_t)Y * w + x / 2), *f = d + 4 * ((size_t)Y * w + X); float* t = u + 4 * ((size_t)y * W + x);
            for (int c = 0; c < 4; c++) t[c] = fminf(255, fmaxf(0, t[c] + .5625f * a[c] + .1875f * (b[c] + e[c]) + .0625f * f[c])); }
    }
    for (size_t i = 0; i < n * 16; i++) out[i] = (u8)(u[i] + .5f);
    free(u); free(d);
}
static u32 blocks(u32 w, u32 h) { return (w + 3) / 4 * ((h + 3) / 4) * 16; }
static void work(pic* p)
{
    const u32 w = p->w, h = p->h; u8* in = malloc((size_t)w * h * 4); unpack(p, in);
    size_t solid = 0; long rough = 0, seen = 0;     /* a photograph: nothing see-through, and hardly two neighbours alike */
    for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) { const u8* c = in + 4 * ((size_t)y * w + x); if (c[3] > 250) solid++;
        if (x && (x & 3) == 0 && c[3] > 128) { int d = 0; for (int k = 0; k < 3; k++) d += abs(c[k] - c[k - 4]); seen++; if (d > 9 && d < 200) rough++; } }
    const int photo = (size_t)w * h >= 60000 && solid * 100 > (size_t)w * h * 90 && rough * 100 > seen * 20;
    const int F = 2; u32 W = w * F, H = h * F, levels = 1; while ((W >> levels) >= 4 && (H >> levels) >= 4 && levels < 5) levels++;
    u8* big = malloc((size_t)W * H * 4); if (p->flat) { fetch(p, big); free(p->flat); } else enlarge(in, w, h, F, photo, big);
    free(in);
    u32 bytes = 0; for (u32 m = 0; m < levels; m++) bytes += blocks(W >> m, H >> m);
    p->out = malloc(bytes); p->e = (entry){ hash_of(p->data, p->bytes), w, h, W, H, levels, bytes, 0 }; u8* o = p->out;
    for (u32 m = 0; m < levels; m++) { const u32 a = W >> m, b = H >> m;
        for (u32 y = 0; y < b; y += 4) for (u32 x = 0; x < a; x += 4, o += 16) { u8 t[16][4]; for (int i = 0; i < 16; i++) memcpy(t[i], big + 4 * ((size_t)cl(y + i / 4, b) * a + cl(x + i % 4, a)), 4); block(t, o); }
        if (m + 1 < levels) { const u32 c = W >> (m + 1), d = H >> (m + 1); for (u32 y = 0; y < d; y++) for (u32 x = 0; x < c; x++) { u32 s[4] = { 0 };
            for (int i = 0; i < 4; i++) { const u8* f = big + 4 * ((size_t)(2 * y + i / 2) * a + 2 * x + i % 2); for (int k = 0; k < 3; k++) s[k] += f[k] * (f[3] + 1u); s[3] += f[3]; }
            u8* to = big + 4 * ((size_t)y * c + x); for (int k = 0; k < 3; k++) to[k] = (s[k] + (s[3] + 4) / 2) / (s[3] + 4); to[3] = (s[3] + 2) / 4; } } }
    free(big);
}
static int larger(const void* a, const void* b) { const pic *x = a, *y = b; const u64 m = (u64)x->w * x->h, n = (u64)y->w * y->h; return m < n ? 1 : m > n ? -1 : 0; }
static int byhash(const void* a, const void* b) { const u64 x = ((const pic*)a)->e.hash, y = ((const pic*)b)->e.hash; return x < y ? -1 : x > y; }
int main(int c, char** a)
{
    if (c < 3) return 2;
    const int only = c > 3 && !strcmp(a[1], "sheets"); if (only) a++;
    if (!only && c > 3) omp_set_num_threads(atoi(a[3]));
    FILE* f = fopen(a[1], "rb"); if (!f) return 1; fseek(f, 0, SEEK_END); const long size = ftell(f); rewind(f); u8* all = malloc(size); if (fread(all, 1, size, f) != (size_t)size) return 1; fclose(f);
    pic* p = NULL; int n = 0; u64 total = 0, done = 0;
    for (long i = 0; i + 20 <= size;) { if (!(n & 1023)) p = realloc(p, (n + 1024) * sizeof *p); pic x = { 0 }; memcpy(&x, all + i, 20); x.data = all + i + 20; i += 20 + x.bytes; if (i > size) break; p[n++] = x; total += (u64)x.w * x.h; }
    if (only || c > 4) lay_out(p, n);
    if (only) return write_sheets(p, n, a[2]);
    if (c > 4 && read_sheets(a[4])) { fprintf(stderr, "hd_ui: a sheet is missing or has the wrong size\n"); return 1; }
    qsort(p, n, sizeof *p, larger);
#pragma omp parallel for schedule(dynamic, 1)
    for (int i = 0; i < n; i++) { work(&p[i]); u64 now;
#pragma omp atomic capture
        now = done += (u64)p[i].w * p[i].h;
#pragma omp critical
        { printf("%d\n", (int)(now * 100 / total)); fflush(stdout); } }
    qsort(p, n, sizeof *p, byhash); int m = 0; for (int i = 0; i < n; i++) if (!i || p[i].e.hash != p[i - 1].e.hash) p[m++] = p[i];
    u64 at = (16 + (u64)m * sizeof(entry) + 4095) & ~4095ull; for (int i = 0; i < m; i++) { p[i].e.at = at; at += p[i].e.bytes; }
    if (!(f = fopen(a[2], "wb"))) return 1; const u32 head[4] = { 0x4448534d, 0x00314955, (u32)m, 0 }; fwrite(head, 16, 1, f);
    for (int i = 0; i < m; i++) fwrite(&p[i].e, sizeof(entry), 1, f);
    for (int i = 0; i < m; i++) { fseek(f, p[i].e.at, SEEK_SET); if (fwrite(p[i].out, 1, p[i].e.bytes, f) != p[i].e.bytes) return 1; }
    return fclose(f) ? 1 : 0;
}
