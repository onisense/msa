/* The unpacking task of the game's files (edgezlib): one call unpacks a block of up to 64 KB of raw deflate data, and the
 * lifted code took 5 ms and more for it, a byte at a time. This does the same with 64-bit reads and tables. Included by the
 * module's rewritten source only (tools/spu_regcache.py, FAST_AT). */
#ifndef SPU_FAST_INFLATE_H
#define SPU_FAST_INFLATE_H
#include <stdint.h>
#include <string.h>

#define FZ_LBITS 11
#define FZ_DBITS 9
/* An entry: bits 0-7 the length of the code (within its table), 8-15 kind or extra bits, 16-31 the value.
 * Kinds: 0x80 a literal, 0x40 the end, 0x20 a table behind (its bits in the low nibble, its place the value), 0xFF no such code. */
typedef struct { uint32_t l[(1 << FZ_LBITS) + 1024], d[(1 << FZ_DBITS) + 512]; } fz_tables;
static const uint16_t fz_lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t fz_lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t fz_dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t fz_dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };

static uint32_t fz_entry(int dist, unsigned s)
{
    if (dist) return s < 30 ? (uint32_t)fz_dbase[s] << 16 | (uint32_t)fz_dext[s] << 8 : 0xFF00u;
    if (s < 256) return s << 16 | 0x8000u;
    if (s == 256) return 0x4000u;
    return s < 286 ? (uint32_t)fz_lbase[s - 257] << 16 | (uint32_t)fz_lext[s - 257] << 8 : 0xFF00u;
}
static uint32_t fz_rev(uint32_t c, unsigned n) { uint32_t r = 0; while (n--) { r = r << 1 | (c & 1u); c >>= 1; } return r; }
/* 0: these lengths are no complete code (a single code of one bit is allowed, as in zlib) */
static int fz_build(uint32_t* t, unsigned cap, unsigned bits, const uint8_t* len, unsigned n, int dist)
{
    unsigned count[16] = { 0 }, next[16], most = 0; int left = 1;
    for (unsigned i = 0; i < n; i++) count[len[i]]++;
    count[0] = 0;
    for (unsigned k = 1, c = 0; k < 16; k++) { next[k] = c = (c + count[k - 1]) << 1; left = left * 2 - (int)count[k]; if (left < 0) return 0; if (count[k]) most = k; }
    if (left && !(dist && most <= 1)) return 0;
    for (unsigned i = 0; i < 1u << bits; i++) t[i] = 0xFF00u;
    unsigned used = 1u << bits;
    const unsigned low = (1u << bits) - 1u, deep = most > bits ? most - bits : 0;
    for (unsigned s = 0; s < n; s++) {
        const unsigned k = len[s]; if (!k) continue;
        const uint32_t r = fz_rev(next[k]++, k), e = fz_entry(dist, s);
        if (k <= bits) { for (uint32_t i = r; i < 1u << bits; i += 1u << k) t[i] = e | k; continue; }
        uint32_t* const head = &t[r & low];
        if (*head == 0xFF00u) {
            if (used + (1u << deep) > cap) return 0;
            for (unsigned i = 0; i < 1u << deep; i++) t[used + i] = 0xFF00u;
            *head = used << 16 | (0x20u | deep) << 8 | bits; used += 1u << deep;
        }
        for (uint32_t i = r >> bits; i < 1u << deep; i += 1u << (k - bits)) t[(*head >> 16) + i] = e | (k - bits);
    }
    return 1;
}
/* The whole stream, at most `room` bytes at `out` (64 more may be written over); the number of bytes, or -1. */
static __attribute__((noinline)) int64_t fz_inflate(uint8_t* const out, uint32_t room, const uint8_t* in, uint32_t size)
{
    static __thread fz_tables T;
    const uint8_t* const in_end = in + size; uint64_t b = 0; unsigned n = 0; uint32_t at = 0; int last;
#define FZ_FILL() do { if (__builtin_expect(in_end - in >= 8, 1)) { uint64_t w_; memcpy(&w_, in, 8); b |= w_ << n; in += (63u - n) >> 3; n |= 56u; } \
                       else while (n <= 56u && in < in_end) { b |= (uint64_t)*in++ << n; n += 8u; } } while (0)
#define FZ_TAKE(k) do { if (__builtin_expect(n < (unsigned)(k), 0)) return -1; b >>= (k); n -= (unsigned)(k); } while (0)
    do {
        FZ_FILL(); if (n < 3) return -1;
        last = (int)(b & 1u); const unsigned type = (unsigned)(b >> 1) & 3u; FZ_TAKE(3);
        if (type == 3) return -1;
        if (type == 0) {
            FZ_TAKE(n & 7u); in -= n >> 3; b = 0; n = 0;
            if (in_end - in < 4) return -1;
            const uint32_t k = (uint32_t)in[0] | (uint32_t)in[1] << 8; if ((k ^ ((uint32_t)in[2] | (uint32_t)in[3] << 8)) != 0xFFFFu) return -1;
            in += 4; if ((size_t)(in_end - in) < k || room - at < k) return -1;
            memcpy(out + at, in, k); in += k; at += k; continue;
        }
        uint8_t len[320];
        if (type == 1) {
            memset(len, 8, 144); memset(len + 144, 9, 112); memset(len + 256, 7, 24); memset(len + 280, 8, 8);
            uint8_t d[32]; memset(d, 5, 32);
            if (!fz_build(T.l, sizeof T.l / 4, FZ_LBITS, len, 288, 0) || !fz_build(T.d, sizeof T.d / 4, FZ_DBITS, d, 32, 1)) return -1;
        } else {
            static const uint8_t order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
            const unsigned nl = 257u + (b & 31u), nd = 1u + (b >> 5 & 31u), nc = 4u + (b >> 10 & 15u); FZ_TAKE(14);
            uint8_t cl[19] = { 0 }; uint8_t ct[128]; unsigned cn[8] = { 0 }, nx[8]; int left = 1;
            for (unsigned i = 0; i < nc; i++) { FZ_FILL(); cl[order[i]] = (uint8_t)(b & 7u); FZ_TAKE(3); }
            for (unsigned i = 0; i < 19; i++) cn[cl[i]]++;
            cn[0] = 0;
            for (unsigned k = 1, c = 0; k < 8; k++) { nx[k] = c = (c + cn[k - 1]) << 1; left = left * 2 - (int)cn[k]; if (left < 0) return -1; }
            if (left) return -1;
            for (unsigned s = 0; s < 19; s++) if (cl[s]) for (uint32_t i = fz_rev(nx[cl[s]]++, cl[s]); i < 128; i += 1u << cl[s]) ct[i] = (uint8_t)(s << 3 | cl[s]);
            for (unsigned i = 0; i < nl + nd;) {
                FZ_FILL(); const unsigned c = ct[b & 127u], s = c >> 3; FZ_TAKE(c & 7u);
                if (s < 16) { len[i++] = (uint8_t)s; continue; }
                unsigned k; uint8_t v = 0;
                if (s == 16) { if (!i) return -1; v = len[i - 1]; k = 3u + (b & 3u); FZ_TAKE(2); }
                else if (s == 17) { k = 3u + (b & 7u); FZ_TAKE(3); }
                else { k = 11u + (b & 127u); FZ_TAKE(7); }
                if (i + k > nl + nd) return -1;
                memset(len + i, v, k); i += k;
            }
            if (nl > 286 || !len[256] || !fz_build(T.l, sizeof T.l / 4, FZ_LBITS, len, nl, 0) || !fz_build(T.d, sizeof T.d / 4, FZ_DBITS, len + nl, nd, 1)) return -1;
        }
        for (;;) {
            FZ_FILL();                                              /* 56 bits or all there are */
            uint32_t e = T.l[b & ((1u << FZ_LBITS) - 1u)];
            if (e & 0x8000u && (e & 0xFF00u) != 0xFF00u) {          /* up to three literals in one go */
                FZ_TAKE(e & 0xFFu); if (at >= room) return -1;
                out[at++] = (uint8_t)(e >> 16); e = T.l[b & ((1u << FZ_LBITS) - 1u)];
                if (e & 0x8000u && (e & 0xFF00u) != 0xFF00u) {
                    FZ_TAKE(e & 0xFFu); if (at >= room) return -1;
                    out[at++] = (uint8_t)(e >> 16); continue;
                }
                FZ_FILL();
            }
            if ((e & 0xFF00u) != 0xFF00u && (e & 0x2000u)) { FZ_TAKE(e & 0xFFu); e = T.l[(e >> 16) + (b & ((1u << (e >> 8 & 15u)) - 1u))]; }
            if ((e & 0xFF00u) == 0xFF00u) return -1;
            FZ_TAKE(e & 0xFFu);
            if (e & 0x8000u) { if (at >= room) return -1; out[at++] = (uint8_t)(e >> 16); continue; }
            if (e & 0x4000u) break;
            unsigned x = e >> 8 & 31u; const uint32_t k = (e >> 16) + (uint32_t)(b & ((1u << x) - 1u)); FZ_TAKE(x);
            FZ_FILL();
            e = T.d[b & ((1u << FZ_DBITS) - 1u)];
            if ((e & 0xFF00u) != 0xFF00u && (e & 0x2000u)) { FZ_TAKE(e & 0xFFu); e = T.d[(e >> 16) + (b & ((1u << (e >> 8 & 15u)) - 1u))]; }
            if ((e & 0xFF00u) == 0xFF00u) return -1;
            FZ_TAKE(e & 0xFFu); x = e >> 8 & 31u;
            const uint32_t back = (e >> 16) + (uint32_t)(b & ((1u << x) - 1u)); FZ_TAKE(x);
            if (back > at || k > room - at) return -1;
            uint8_t* d = out + at; const uint8_t* s = d - back; at += k;
            if (back >= 16u && room - at >= 32u) { for (uint32_t i = 0; i < k; i += 16u) memcpy(d + i, s + i, 16); }
            else if (back == 1u) memset(d, *s, k);
            else for (uint32_t i = 0; i < k; i++) d[i] = s[i];
        }
    } while (!last);
#undef FZ_FILL
#undef FZ_TAKE
    return at;
}
/* The task's own function: r3 where to, r4 how much, r5 from where, r6 how much of that. The packed bytes lie at the end of
 * the place they are unpacked to, so it goes by way of a buffer. 0: nothing was done. */
static __attribute__((noinline)) int spu_fast_inflate(uint8_t* ls, uint32_t to, uint32_t n, uint32_t from, uint32_t size)
{
    static __thread uint8_t buf[0x10000 + 64];
    if (!n || n > 0x10000u || !size || to > 0x40000u - n || from > 0x40000u || size > 0x40000u - from) return 0;
    if (fz_inflate(buf, n, ls + from, size) != (int64_t)n) return 0;
    memcpy(ls + to, buf, n);
    return 1;
}
#endif
