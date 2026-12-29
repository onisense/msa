/* Local-store access for lifted code rewritten by tools/spu_regcache.py.
 *
 * The lift names every SPU register as ctx->gpr[n]. A local-store write can
 * alias that array as far as the compiler knows, so each instruction loaded
 * its operands from memory and stored its result back. The rewrite keeps the
 * registers of one function in locals and touches ctx->gpr only where control
 * leaves the function; these two then need only the local-store pointer.
 * The SPU_LS_* diagnostics of spu_ls_read128/write128 are not taken here:
 * build with PORT_SPU_REGCACHE=OFF to use them. */
#ifndef SPU_REGCACHE_H
#define SPU_REGCACHE_H
#include "spu_context.h"
#if defined(__SSE4_1__)
#include <smmintrin.h>
static inline __attribute__((always_inline)) u128 spu_rc_ls_read(const uint8_t* ls, uint32_t lsa)
{
    const __m128i swap = _mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3);
    u128 v;
    _mm_storeu_si128((__m128i*)&v, _mm_shuffle_epi8(
        _mm_loadu_si128((const __m128i*)(ls + (lsa & (SPU_LS_MASK & ~0xFu)))), swap));
    return v;
}
static inline __attribute__((always_inline)) void spu_rc_ls_write(uint8_t* ls, uint32_t lsa, u128 v)
{
    const __m128i swap = _mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3);
    _mm_storeu_si128((__m128i*)(ls + (lsa & (SPU_LS_MASK & ~0xFu))),
                     _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)&v), swap));
}
/* First words (tools/spu_lanes.py): a register of which nobody reads more is a plain number, wN in the code. */
#ifdef SPU_RC_CHECKED
#define spu_rc_x(w) spu_rc_x_at(w, 0xD1000000u | __LINE__)                  /* a reader of the rest shows, and where it is from */
static inline __attribute__((always_inline)) u128 spu_rc_x_at(uint32_t w, uint32_t rest)
{
    u128 v;
    v._u32[0] = w; v._u32[1] = v._u32[2] = v._u32[3] = rest;
    return v;
}
#else
static inline __attribute__((always_inline)) u128 spu_rc_x(uint32_t w)       /* for an operation there is only a vector one of */
{
    u128 v;
    _mm_storeu_si128((__m128i*)&v, _mm_cvtsi32_si128((int)w));
    return v;
}
#endif
/* A link: its other words are 0, also in the check build, as a job may send its stack's rests out as padding. */
static inline __attribute__((always_inline)) u128 spu_rc_link(uint32_t w)
{
    u128 v;
    _mm_storeu_si128((__m128i*)&v, _mm_cvtsi32_si128((int)w));
    return v;
}
static inline __attribute__((always_inline)) uint32_t spu_rc_be32(const uint8_t* p)
{
    uint32_t w;
    memcpy(&w, p, 4);
    return __builtin_bswap32(w);
}
/* The first word of the quadword at lsa, and the one that `turn` bytes of rotation would bring there. */
static inline __attribute__((always_inline)) uint32_t spu_rc_ls_word(const uint8_t* ls, uint32_t lsa)
{
    return spu_rc_be32(ls + (lsa & (SPU_LS_MASK & ~0xFu)));
}
static inline __attribute__((always_inline)) uint32_t spu_rc_word(const uint8_t* ls, uint32_t lsa, uint32_t turn)
{
    const uint8_t* const q = ls + (lsa & (SPU_LS_MASK & ~0xFu));
    turn &= 15;
    if (__builtin_expect(turn <= 12, 1)) return spu_rc_be32(q + turn);
    return spu_rc_be32(q + 12) << 8 * (turn - 12) | spu_rc_be32(q) >> 8 * (16 - turn);
}
/* A word, halfword or byte put into the quadword at lsa: at the place cwd, chd and cbd make a control for. */
static inline __attribute__((always_inline)) void spu_rc_put4(uint8_t* ls, uint32_t lsa, uint32_t place, uint32_t w)
{
    w = __builtin_bswap32(w);
    memcpy(ls + (lsa & (SPU_LS_MASK & ~0xFu)) + (place & 12), &w, 4);
}
static inline __attribute__((always_inline)) void spu_rc_put2(uint8_t* ls, uint32_t lsa, uint32_t place, uint32_t w)
{
    const uint16_t h = __builtin_bswap16((uint16_t)w);
    memcpy(ls + (lsa & (SPU_LS_MASK & ~0xFu)) + (place & 14), &h, 2);
}
static inline __attribute__((always_inline)) void spu_rc_put1(uint8_t* ls, uint32_t lsa, uint32_t place, uint32_t w)
{
    ls[(lsa & (SPU_LS_MASK & ~0xFu)) + (place & 15)] = (uint8_t)w;
}
static inline __attribute__((always_inline)) uint32_t spu_rc_shl(uint32_t a, uint32_t n)   { return n & 32 ? 0 : a << (n & 31); }
static inline __attribute__((always_inline)) uint32_t spu_rc_rotm(uint32_t a, uint32_t n)  { n = 0u - n; return n & 32 ? 0 : a >> (n & 31); }
static inline __attribute__((always_inline)) uint32_t spu_rc_rotma(uint32_t a, uint32_t n) { n = 0u - n; return (uint32_t)((int32_t)a >> (n & 32 ? 31 : n & 31)); }
static inline __attribute__((always_inline)) uint32_t spu_rc_rot(uint32_t a, uint32_t n)   { return a << (n & 31) | a >> (-n & 31); }
/* A shuffle by cdd's control, and by the one that copies the first word. */
#define spu_shufb_insd(a, b, c) spu_shufb_ins(a, b, c)
static inline __attribute__((always_inline)) u128 spu_shufb_dup(u128 a)
{
    u128 v;
    _mm_storeu_si128((__m128i*)&v, _mm_shuffle_epi32(_mm_loadu_si128((const __m128i*)&a), 0));
    return v;
}
/* A shuffle by a control that is known when the code is made: the compiler finds the one or two instructions for it.
 * perm: all of one register, or 0, 0x80 and 0xFF. What follows the four words is for spu_regcache.py. */
static inline __attribute__((always_inline)) u128 spu_rc_control(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    u128 v; v._u32[0] = a; v._u32[1] = b; v._u32[2] = c; v._u32[3] = d; return v;
}
#ifdef SPU_RC_CHECKED
static __attribute__((noinline, unused)) u128 spu_shufb_same(u128 a, u128 b, u128 c, uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3)
{
    static int told;
    if ((c._u32[0] != c0 || c._u32[1] != c1 || c._u32[2] != c2 || c._u32[3] != c3) && told++ < 20)
        fprintf(stderr, "[rc-stale] a shuffle by %08X %08X %08X %08X, not by %08X %08X %08X %08X as its module says (%s)\n",
                c._u32[0], c._u32[1], c._u32[2], c._u32[3], c0, c1, c2, c3, __BASE_FILE__);
    return spu_shufb(a, b, c);
}
#endif
#define spu_shufb_c(a, b, c0, c1, c2, c3, reg) spu_shufb(a, b, spu_rc_control(c0, c1, c2, c3))
static inline __attribute__((always_inline)) u128 spu_rc_perm(u128 a, u128 c) { return spu_shufb(a, a, c); }
#define spu_perm_c(a, c0, c1, c2, c3, reg, other, which) spu_rc_perm(a, spu_rc_control(c0, c1, c2, c3))
/* The MFC parameter channels only latch a value (mfc_channel_write); a DMA
 * command is five of them and one spu_wrch(MFC_Cmd). SPU_CHHIST does not count these. */
void spu_mfc_cmd(spu_context* ctx, uint32_t cmd);
void spu_mfc_tag_update(spu_context* ctx, uint32_t v);
static inline __attribute__((always_inline)) void spu_rc_wrch(spu_context* ctx, uint32_t ch, u128 v)
{
    switch (ch) {
    case 16: ctx->mfc_lsa  = spu__w0(v); break;
    case 17: ctx->mfc_eah  = spu__w0(v); break;
    case 18: ctx->mfc_eal  = spu__w0(v); break;
    case 19: ctx->mfc_size = spu__w0(v); break;
    case 20: ctx->mfc_tag  = spu__w0(v) & 0x1F; break;
    case 22: ctx->mfc_tag_mask = spu__w0(v); break;
    case 21: spu_mfc_cmd(ctx, spu__w0(v)); break;          /* spu_channels.c: the short path */
    case 23: spu_mfc_tag_update(ctx, spu__w0(v)); break;
    default: spu_wrch(ctx, ch, v); break;
    }
}
#define spu_wrch(ctx, ch, v) spu_rc_wrch(ctx, ch, v)
/* The tag status and the atomic result are plain fields. */
static inline __attribute__((always_inline)) u128 spu_rc_rdch(spu_context* ctx, uint32_t ch)
{
    if (__builtin_constant_p(ch) && (ch == 24 || ch == 27) && !ctx->stop_request)
        return spu_make_preferred_u32(ch == 24 ? ctx->mfc_tag_status : ctx->atomic_stat);
    return spu_rdch(ctx, ch);
}
#define spu_rdch(ctx, ch) spu_rc_rdch(ctx, ch)
#include "spu_fast_cull.h"
#include "spu_fast_dxt.h"
#include "spu_fast_squash.h"
#include "spu_fast_rush.h"
#include "spu_fast_inflate.h"
#include "spu_fast_wws.h"
#include "spu_fast_sound.h"
#include "spu_fast_hier.h"
/* A tail call to a function that spu_regcache.py put into this one: under the same
 * conditions as SPU_DIRECT's jump a goto, otherwise on to the SPU_DIRECT that follows. */
#ifdef SPU_DIRECT_TAILCALLS
#define SPU_NEXT(ctx, PC, label) do {                                                          \
        (ctx)->pc = (uint32_t)(PC);                                                            \
        if (__builtin_expect(g_spu_direct > 0, 1) && ((uint32_t)(PC) & SPU_LS_MASK) &&         \
            (ctx)->steps && !g_spu_stack_reset_hint[((uint32_t)(PC) >> 2) & 1023u] &&          \
            !((ctx)->int_enable && ((ctx)->event_status & (ctx)->event_mask))) goto label;     \
    } while (0)
#else
#define SPU_NEXT(ctx, PC, label) do { if (0) goto label; } while (0)
#endif
/* A call that came back to its return address with nothing pending: spu_drain_call would look and
 * return, 40 bytes of saved registers and an interrupt frame later. */
extern int g_ps3_jr;                                        /* PS3_JOBREC, spu_jobrec.c: it watches the returns */
#ifndef SPU_RC_TEST
static inline __attribute__((always_inline)) void spu_rc_drain_call(spu_context* ctx, uint32_t ret)
{
    if (__builtin_expect(!g_spu_trampoline_fn && !((ctx->pc ^ ret) & SPU_LS_MASK) &&
                         ctx->host_depth < g_spu_depth_guard_limit / 2 && g_ps3_jr <= 0, 1)) return;
    spu_drain_call(ctx, ret);
}
#define spu_drain_call(ctx, ret) spu_rc_drain_call(ctx, ret)
#endif
/* SPU_DIRECT and SPU_NEXT in the modules made by the compiler (spu_regcache.py, onward()): forward without looking, and
 * backward with a look for an interrupt and the run's first step. None of them has a stack-reset entry. */
#if defined(SPU_DIRECT_TAILCALLS) && !defined(SPU_RC_TEST)
#define SPU_RC_ON(ctx, PC, FN) do { (ctx)->pc = (uint32_t)(PC); __attribute__((musttail)) return FN(ctx); } while (0)
#define SPU_RC_GO(ctx, PC, label) do { (ctx)->pc = (uint32_t)(PC); goto label; } while (0)
#define SPU_RC_LOOK(ctx, PC, label) do {                                                       \
        (ctx)->pc = (uint32_t)(PC);                                                            \
        if (__builtin_expect(!((ctx)->int_enable && ((ctx)->event_status & (ctx)->event_mask)), 1) && \
            (ctx)->steps && __builtin_expect(g_spu_direct > 0, 1) && ((uint32_t)(PC) & SPU_LS_MASK)) \
            goto label; } while (0)
#define SPU_RC_BACK(ctx, PC, FN) do {                                                          \
        (ctx)->pc = (uint32_t)(PC);                                                            \
        if (__builtin_expect(!((ctx)->int_enable && ((ctx)->event_status & (ctx)->event_mask)), 1) && \
            (ctx)->steps && __builtin_expect(g_spu_direct > 0, 1) && ((uint32_t)(PC) & SPU_LS_MASK)) \
            __attribute__((musttail)) return FN(ctx);                                          \
        g_spu_trampoline_fn = FN; return; } while (0)
#else
#define SPU_RC_ON(ctx, PC, FN) SPU_DIRECT(ctx, PC, FN)
#define SPU_RC_GO(ctx, PC, label) SPU_NEXT(ctx, PC, label)
#define SPU_RC_LOOK(ctx, PC, label) SPU_NEXT(ctx, PC, label)
#define SPU_RC_BACK(ctx, PC, FN) SPU_DIRECT(ctx, PC, FN)
#endif
/* SPU_RC_CHECK=1 (spu_regcache.py, "which registers somebody will still read"): a register the liveness analysis leaves
 * in its local gets rubbish in the context and a mark; a load of a marked one is reported (spu_channels.c). */
extern __thread uint64_t g_spu_rc_stale[2], g_spu_rc_upper[2];      /* not stored at all; stored but for the first word */
extern __thread const char* g_spu_rc_who[128];                      /* who left it so */
extern void spu_rc_stale_read(spu_context* ctx, uint64_t hi, uint64_t lo, const char* fn);
static inline void spu_rc_rubbish(spu_context* ctx, int r, int from, const char* who)
{
    /* A link's other words are known to be 0, and end up in the stack where a job may send them out as padding. */
    memset(&ctx->gpr[r]._u32[from], r || !from ? 0xDB : 0, 16 - 4 * (size_t)from);
    g_spu_rc_who[r] = who;
}
#define SPU_RC_UPPER(ctx, H, L, WH, WL) do { uint64_t _h = (H), _l = (L);                                             \
        g_spu_rc_upper[0] = (g_spu_rc_upper[0] | _h) & ~(WH); g_spu_rc_upper[1] = (g_spu_rc_upper[1] | _l) & ~(WL);     \
        for (; _h; _h &= _h - 1) spu_rc_rubbish(ctx, 64 + __builtin_ctzll(_h), 1, __func__);                      \
        for (; _l; _l &= _l - 1) spu_rc_rubbish(ctx, __builtin_ctzll(_l), 1, __func__); } while (0)
#define SPU_RC_FRESH_W(ctx, H, L) do { if (__builtin_expect(((H) & g_spu_rc_stale[0]) | ((L) & g_spu_rc_stale[1]), 0)) \
        spu_rc_stale_read(ctx, (H) & g_spu_rc_stale[0], (L) & g_spu_rc_stale[1], __func__); } while (0)
#define SPU_RC_STALE(ctx, H, L, SH, SL) do { uint64_t _h = (H), _l = (L);                                             \
        g_spu_rc_stale[0] = (g_spu_rc_stale[0] | _h) & ~(SH); g_spu_rc_stale[1] = (g_spu_rc_stale[1] | _l) & ~(SL);     \
        g_spu_rc_upper[0] &= ~(SH); g_spu_rc_upper[1] &= ~(SL);                                                         \
        for (; _h; _h &= _h - 1) spu_rc_rubbish(ctx, 64 + __builtin_ctzll(_h), 0, __func__);                              \
        for (; _l; _l &= _l - 1) spu_rc_rubbish(ctx, __builtin_ctzll(_l), 0, __func__); } while (0)
#define SPU_RC_FRESH(ctx, H, L) do { const uint64_t _h = (H) & (g_spu_rc_stale[0] | g_spu_rc_upper[0]),              \
        _l = (L) & (g_spu_rc_stale[1] | g_spu_rc_upper[1]);                                                             \
        if (__builtin_expect(_h | _l, 0)) spu_rc_stale_read(ctx, _h, _l, __func__); } while (0)
/* The same ahead of a loop, where a register is loaded if some way to it has changed it: the values may never be used. */
#define SPU_RC_MAYBE(ctx, H, L) do { if (__builtin_expect(((H) & g_spu_rc_stale[0]) | ((L) & g_spu_rc_stale[1]), 0))  \
        spu_rc_stale_read(ctx, (H) & g_spu_rc_stale[0], (L) & g_spu_rc_stale[1], 0); } while (0)
/* bi and bisl into this module (spu_regcache.py, indirect()): rc_at, rc_fn, SPU_RC_LO and SPU_RC_N are the module's. */
#if defined(SPU_DIRECT_TAILCALLS) && !defined(SPU_RC_TEST)
#ifdef SPU_RC_CHECKED      /* spu_lanes.py takes a whole program's pointers to be its own functions': one that is not */
extern void spu_rc_out(spu_context* ctx, uint32_t to, const char* fn);
#define SPU_RC_OUT(ctx, t, k, skip) if (!(k) || (!(skip) && ((k) & 0x4000u))) spu_rc_out(ctx, t, __func__)
#else
#define SPU_RC_OUT(ctx, t, k, skip) (void)0
#endif
#define SPU_RC_FIND(ctx, skip)                                                                 \
        const uint32_t _t = (ctx)->pc & SPU_LS_MASK, _i = (_t - SPU_RC_LO) >> 2;               \
        const uint32_t _k = _i < SPU_RC_N && !(_t & 3u) ? rc_at[_i] : 0;                       \
        const int _ok = _k && !(_k & (skip)) && __builtin_expect(g_spu_direct > 0, 1) &&       \
            (ctx)->steps && !g_spu_stack_reset_hint[(_t >> 2) & 1023u] && !((ctx)->irq_saved && (ctx)->int_enable) && \
            !((ctx)->int_enable && ((ctx)->event_status & (ctx)->event_mask));                 \
        SPU_RC_OUT(ctx, _t, _k, skip)
#define SPU_RC_JUMP(ctx) do { SPU_RC_FIND(ctx, 0x8000u);                                       \
        if (_ok) { (ctx)->pc = _t; __attribute__((musttail)) return rc_fn[_k & 0x3FFFu](ctx); } } while (0)
#define SPU_RC_CALL(ctx) do { SPU_RC_FIND(ctx, 0u);                                            \
        if (_ok) { (ctx)->pc = _t; rc_fn[_k & 0x3FFFu](ctx); } else spu_indirect_branch(ctx); } while (0)
#else
#define SPU_RC_JUMP(ctx) ((void)0)
#define SPU_RC_CALL(ctx) spu_indirect_branch(ctx)
#endif
/* The recursive half of MultiStream's biquad filter, four samples a turn:
 *     y[n] = c2 * y[n-2] + (c1 * y[n-1] + x[n]), in place, big-endian floats at p.
 * The lift read, merged and rewrote a whole quadword for every sample, so each
 * sample waited for the previous one to go through memory. This runs the same
 * operations in the same order on scalars, for every turn but the last, which
 * the lifted loop still does: it leaves the scratch registers as it always did.
 * It stops before a turn with a value the fast SPU arithmetic would hand to its
 * exact path (spu__x8_native). A zero's sign cannot matter between the steps,
 * so only stored values are made +0. y1/y2 come back in every lane; the loop's
 * later code uses the preferred one only. Needs the SPU_FLOAT_RZ mode. */
#if defined(SPU_FLOAT_RZ_STATIC) && defined(__FMA__)
static inline __attribute__((always_inline)) void spu_rc_biquad4(uint8_t* ls, u128* p1, u128* p, u128* y1, u128* y2,
                                                                 u128* i, u128 c2, u128 c1, u128 n)
{
    const uint32_t at = p->_u32[0];
    const int32_t left = (int32_t)(n._u32[0] - i->_u32[0]);
    if (left <= 4 || left > 0x10000 || (at & 3u) || p1->_u32[0] != at + 4u ||
        at >= SPU_LS_SIZE || at + 4u * (uint32_t)left + 16u > SPU_LS_SIZE) return;
    const __m128i swap = _mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3);
    const __m128i mask = _mm_set1_epi32(0x7fffffff), top = _mm_set1_epi32(0x7f7fffff);
    const __m128 a1 = _mm_set_ss(c1._f32[0]), a2 = _mm_set_ss(c2._f32[0]);
    __m128 u = _mm_set_ss(y1->_f32[0]), v = _mm_set_ss(y2->_f32[0]);      /* y[n-1], y[n-2] */
    const uint32_t turns = ((uint32_t)left + 3u) / 4u - 1u;
    uint32_t k = 0;
#ifdef __AVX2__
    /* Eight samples at once. Put into itself, the recursion says what each of them owes to the eight inputs (h, the answer to
     * a single 1) and to the two outputs before: y[i] = sum of h[i-j]*x[j] + h[i+1]*y1 + c2*h[i]*y2. So only one step in eight
     * waits for the one before it. The rounding differs from the one-by-one way in the last bits, as between two mixers. */
    if (turns >= 4) {
        const float c1f = c1._f32[0], c2f = c2._f32[0];
        float h[17] = { 0, 0, 0, 0, 0, 0, 0, 1.0f };             /* h[i] at 7 + i */
        for (int j = 1; j < 9; j++) h[7 + j] = c1f * h[6 + j] + c2f * h[5 + j];
        const __m256 H0 = _mm256_loadu_ps(h + 7), H1 = _mm256_loadu_ps(h + 6), H2 = _mm256_loadu_ps(h + 5), H3 = _mm256_loadu_ps(h + 4),
                     H4 = _mm256_loadu_ps(h + 3), H5 = _mm256_loadu_ps(h + 2), H6 = _mm256_loadu_ps(h + 1);
        const __m256 U = _mm256_loadu_ps(h + 8), V = _mm256_mul_ps(H0, _mm256_set1_ps(c2f));
        const __m256i swap8 = _mm256_broadcastsi128_si256(swap), mask8 = _mm256_set1_epi32(0x7fffffff), top8 = _mm256_set1_epi32(0x7f7fffff);
        const __m256i last = _mm256_setr_epi32(0, 0, 0, 0, 0, 0, 0, 7);
        __m256 y1v = _mm256_broadcastss_ps(u), y2v = _mm256_broadcastss_ps(v);
        for (; k + 2 <= turns; k += 2) {
            uint8_t* q = ls + at + 16u * k;
            float x[8] __attribute__((aligned(32)));
            const __m256 xv = _mm256_castsi256_ps(_mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)q), swap8));
            _mm256_store_ps(x, xv);
            __m256 s = _mm256_mul_ps(_mm256_broadcast_ss(x + 0), H0), w = _mm256_mul_ps(_mm256_broadcast_ss(x + 1), H1);
            s = _mm256_fmadd_ps(_mm256_broadcast_ss(x + 2), H2, s); w = _mm256_fmadd_ps(_mm256_broadcast_ss(x + 3), H3, w);
            s = _mm256_fmadd_ps(_mm256_broadcast_ss(x + 4), H4, s); w = _mm256_fmadd_ps(_mm256_broadcast_ss(x + 5), H5, w);
            s = _mm256_fmadd_ps(_mm256_broadcast_ss(x + 6), H6, s); w = _mm256_add_ps(w, _mm256_and_ps(xv, _mm256_castsi256_ps(_mm256_cmpeq_epi32(last, _mm256_set1_epi32(7)))));
            const __m256 y = _mm256_fmadd_ps(U, y1v, _mm256_fmadd_ps(V, y2v, _mm256_add_ps(s, w)));
            const __m256i r = _mm256_castps_si256(y), mr = _mm256_and_si256(r, mask8);
            if (_mm256_movemask_epi8(_mm256_cmpgt_epi32(top8, mr)) != -1) break;
            _mm256_storeu_si256((__m256i*)q, _mm256_shuffle_epi8(_mm256_andnot_si256(_mm256_cmpeq_epi32(mr, _mm256_setzero_si256()), r), swap8));
            const __m256 hi = _mm256_permute2f128_ps(y, y, 0x11);
            y1v = _mm256_shuffle_ps(hi, hi, 0xFF); y2v = _mm256_shuffle_ps(hi, hi, 0xAA);
        }
        if (k) { u = _mm256_castps256_ps128(y1v); v = _mm256_castps256_ps128(y2v); }
    }
#endif
    for (; k < turns; k++) {
        uint8_t* q = ls + at + 16u * k;
        const __m128 x = _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)q), swap));
        const __m128 t0 = _mm_fmadd_ss(a1, u, x),                         r0 = _mm_fmadd_ss(a2, v, t0);
        const __m128 t1 = _mm_fmadd_ss(a1, r0, _mm_movehdup_ps(x)),       r1 = _mm_fmadd_ss(a2, u, t1);
        const __m128 t2 = _mm_fmadd_ss(a1, r1, _mm_movehl_ps(x, x)),      r2 = _mm_fmadd_ss(a2, r0, t2);
        const __m128 t3 = _mm_fmadd_ss(a1, r2, _mm_shuffle_ps(x, x, 3)),  r3 = _mm_fmadd_ss(a2, r1, t3);
        const __m128i t = _mm_castps_si128(_mm_movelh_ps(_mm_unpacklo_ps(t0, t1), _mm_unpacklo_ps(t2, t3)));
        const __m128i r = _mm_castps_si128(_mm_movelh_ps(_mm_unpacklo_ps(r0, r1), _mm_unpacklo_ps(r2, r3)));
        const __m128i mr = _mm_and_si128(r, mask);
        const __m128i ok = _mm_and_si128(_mm_cmpgt_epi32(top, mr), _mm_cmpgt_epi32(top, _mm_and_si128(t, mask)));
        if (_mm_movemask_epi8(ok) != 0xFFFF) break;
        _mm_storeu_si128((__m128i*)q, _mm_shuffle_epi8(
            _mm_andnot_si128(_mm_cmpeq_epi32(mr, _mm_setzero_si128()), r), swap));
        u = r3; v = r2;
    }
    if (!k) return;
    for (int l = 0; l < 4; l++) {
        const float fu = _mm_cvtss_f32(u), fv = _mm_cvtss_f32(v);
        memcpy(&y1->_u32[l], &fu, 4); memcpy(&y2->_u32[l], &fv, 4);
        if (!(y1->_u32[l] & 0x7fffffffu)) y1->_u32[l] = 0;
        if (!(y2->_u32[l] & 0x7fffffffu)) y2->_u32[l] = 0;
        p->_u32[l] += 16u * k; p1->_u32[l] += 16u * k; i->_u32[l] += 4u * k;
    }
}
#else
#define spu_rc_biquad4(...) ((void)0)
#endif
#else
#error "spu_regcache.h needs SSE4.1"
#endif
#endif
