/* MotorStorm Apocalypse's visibility job (pvsjob), its hottest loops in AVX2.
 *
 * spu_regcache.py puts these calls into the lifted loops they stand in for (FAST_AT). Each does the
 * same single-precision operations in the same order as the SPU code, on eight items at once instead
 * of four components of one, and writes the same local store. They stop, with the registers as the
 * loop would have them, before anything they cannot vouch for: unaligned tables, or values so large
 * that SPU and host floats part ways. Then the lifted loop does that step itself.
 * Rounding (toward zero, denormals as zero) comes from the thread's SPU_FLOAT_RZ mode. */
#ifndef SPU_FAST_CULL_H
#define SPU_FAST_CULL_H
#if defined(SPU_FLOAT_RZ_STATIC) && defined(__AVX2__) && defined(__FMA__)
#include <immintrin.h>
#define SPU_FC static inline __attribute__((always_inline))
SPU_FC uint32_t spu_fc_r32(const uint8_t* ls, uint32_t a) { uint32_t v; memcpy(&v, ls + (a & (SPU_LS_MASK & ~3u)), 4); return __builtin_bswap32(v); }
SPU_FC void spu_fc_w32(uint8_t* ls, uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(ls + (a & (SPU_LS_MASK & ~3u)), &v, 4); }
SPU_FC __m128i spu_fc_quad(const uint8_t* ls, uint32_t a)      /* words in host order, word 0 first */
{
    return _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + (a & (SPU_LS_MASK & ~15u)))),
                            _mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3));
}
/* Sums of products of such values stay far below the range where SPU floats differ. */
#define SPU_FC_BIG 0x53800000                                   /* 2^40 */
SPU_FC __m256i spu_fc_big(__m256 v)
{
    return _mm256_cmpgt_epi32(_mm256_and_si256(_mm256_castps_si256(v), _mm256_set1_epi32(0x7fffffff)), _mm256_set1_epi32(SPU_FC_BIG));
}
/* Eight quadwords to four vectors of their words. */
SPU_FC void spu_fc_soa(const __m128i q[8], __m256* x, __m256* y, __m256* z, __m256* w)
{
    const __m256 a = _mm256_castsi256_ps(_mm256_inserti128_si256(_mm256_castsi128_si256(q[0]), q[4], 1));
    const __m256 b = _mm256_castsi256_ps(_mm256_inserti128_si256(_mm256_castsi128_si256(q[1]), q[5], 1));
    const __m256 c = _mm256_castsi256_ps(_mm256_inserti128_si256(_mm256_castsi128_si256(q[2]), q[6], 1));
    const __m256 d = _mm256_castsi256_ps(_mm256_inserti128_si256(_mm256_castsi128_si256(q[3]), q[7], 1));
    const __m256 e = _mm256_unpacklo_ps(a, b), f = _mm256_unpackhi_ps(a, b), g = _mm256_unpacklo_ps(c, d), h = _mm256_unpackhi_ps(c, d);
    *x = _mm256_shuffle_ps(e, g, 0x44); *y = _mm256_shuffle_ps(e, g, 0xEE);
    *z = _mm256_shuffle_ps(f, h, 0x44); *w = _mm256_shuffle_ps(f, h, 0xEE);
}

SPU_FC __m256i spu_fc_swap(__m256i v) { return _mm256_shuffle_epi8(v, _mm256_broadcastsi128_si256(_mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3))); }
/* The first three words of eight quadwords, one at each of at[], offset by off. */
SPU_FC void spu_fc_rows(const uint8_t* ls, const uint32_t at[8], uint32_t off, __m256* x, __m256* y, __m256* z, __m256* w)
{
    __m256 v[4];
    for (int k = 0; k < 4; k++)
        v[k] = _mm256_castsi256_ps(spu_fc_swap(_mm256_inserti128_si256(_mm256_castsi128_si256(
            _mm_loadu_si128((const __m128i*)(ls + at[k] + off))), _mm_loadu_si128((const __m128i*)(ls + at[k + 4] + off)), 1)));
    const __m256 e = _mm256_unpacklo_ps(v[0], v[1]), f = _mm256_unpackhi_ps(v[0], v[1]);
    const __m256 g = _mm256_unpacklo_ps(v[2], v[3]), h = _mm256_unpackhi_ps(v[2], v[3]);
    *x = _mm256_shuffle_ps(e, g, 0x44); *y = _mm256_shuffle_ps(e, g, 0xEE);
    *z = _mm256_shuffle_ps(f, h, 0x44); *w = _mm256_shuffle_ps(f, h, 0xEE);
}

/* LS 0x92A0 and 0x7BD8: for every plane of a volume, how many planes each sphere is outside of.
 * Went over all spheres once per plane; this goes over them once. 1 = all planes done. */
static __attribute__((noinline, unused)) int spu_fc_planes(uint8_t* ls, uint32_t t, uint32_t volume, uint32_t size, uint32_t planes, uint32_t n, uint32_t idx)
{
    const uint32_t pts = spu_fc_r32(ls, t + 0x30u), out = spu_fc_r32(ls, t + 0x3Cu);
    if ((volume | t | pts | out | idx) & 15u || !n || n > 8192u || !planes || planes > 17u ||
        out >= SPU_LS_SIZE || idx >= SPU_LS_SIZE || pts >= SPU_LS_SIZE || volume >= SPU_LS_SIZE || volume + size > SPU_LS_SIZE) return 0;
    const uint32_t bytes = ((n + 3u) & ~3u) * 4u;
    if (out + bytes > SPU_LS_SIZE || idx + bytes > SPU_LS_SIZE || (out < idx + bytes && idx < out + bytes) ||
        (out < volume + size && volume < out + bytes)) return 0;
    __m256 px[17], py[17], pz[17], pw[17]; __m256i big = _mm256_setzero_si256();
    for (uint32_t k = 0; k < planes; k++) {
        const __m256 p = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, volume + 16u * k)));
        big = _mm256_or_si256(big, spu_fc_big(p));
        px[k] = _mm256_shuffle_ps(p, p, 0x00); py[k] = _mm256_shuffle_ps(p, p, 0x55); pz[k] = _mm256_shuffle_ps(p, p, 0xAA); pw[k] = _mm256_shuffle_ps(p, p, 0xFF);
    }
    uint32_t over = 0;
    for (uint32_t i = 0; i < bytes; i += 32) {
        const int half = i + 16u >= bytes; __m128i q[8]; __m256 x, y, z, r;
        for (int k = 0; k < 8; k++) {
            const uint32_t a = pts + 16u * spu_fc_r32(ls, idx + i + 4u * (uint32_t)(half ? k & 3 : k));
            over |= (a & SPU_LS_MASK) - out < bytes;               /* a point among the results */
            q[k] = spu_fc_quad(ls, a);
        }
        spu_fc_soa(q, &x, &y, &z, &r);
        big = _mm256_or_si256(big, _mm256_or_si256(_mm256_or_si256(spu_fc_big(x), spu_fc_big(y)), _mm256_or_si256(spu_fc_big(z), spu_fc_big(r))));
        if (over) return 0;
        __m256i c = _mm256_setzero_si256();
        for (uint32_t k = 0; k < planes; k++) {
            const __m256 d = _mm256_add_ps(_mm256_fmadd_ps(z, pz[k], _mm256_fmadd_ps(y, py[k], _mm256_mul_ps(x, px[k]))), pw[k]);
            c = _mm256_sub_epi32(c, _mm256_castps_si256(_mm256_cmp_ps(d, r, _CMP_GT_OQ)));
        }
        c = _mm256_shuffle_epi8(c, _mm256_broadcastsi128_si256(_mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3)));
        if (half) _mm_storeu_si128((__m128i*)(ls + out + i), _mm256_castsi256_si128(c));
        else _mm256_storeu_si256((__m256i*)(ls + out + i), c);
    }
    return _mm256_testz_si256(big, big);       /* 0: the lifted loop starts the counts afresh */
}

static inline int spu_fc_spheres(uint8_t* ls, uint32_t obj, uint32_t volume, uint32_t plane, uint32_t n, uint32_t idx)
{
    return plane == volume && spu_fc_planes(ls, spu_fc_r32(ls, obj + 0x10u), volume, 0x120u, spu_fc_r32(ls, volume + 0x110u), n, idx);
}
/* LS 0x9128 (six planes at volume + 0x160, the first already counted) and 0x9558 (as many as the volume says): the same,
 * a call of 0x7BD8 for each plane. All planes but the last; the lifted loop adds that one. Returns how many were done. */
static inline uint32_t spu_fc_six(uint8_t* ls, uint32_t obj)
{
    return !(obj & 15u) && spu_fc_planes(ls, spu_fc_r32(ls, obj + 0x10u), spu_fc_r32(ls, obj + 0x60u) + 0x160u, 0x60u, 5u, spu_fc_r32(ls, obj), spu_fc_r32(ls, obj + 0x30u)) ? 5u : 0u;
}
static inline uint32_t spu_fc_most(uint8_t* ls, uint32_t obj, uint32_t volume, uint32_t n, uint32_t idx)
{
    const uint32_t planes = spu_fc_r32(ls, volume + 0x110u);
    return !(obj & 15u) && planes > 1u && spu_fc_planes(ls, spu_fc_r32(ls, obj + 0x10u), volume, 0x120u, planes - 1u, n, idx) ? planes - 1u : 0u;
}
/* LS 0x7BD8, the whole function: one plane, added to the counts that are there (keep all ones) or in their place (0). */
static __attribute__((noinline, unused)) int spu_fc_plane(uint8_t* ls, uint32_t plane, uint32_t n, uint32_t pts, uint32_t idx, uint32_t out, uint32_t keep)
{
    if ((plane | pts | idx | out) & 15u || !n || n > 8192u || (plane | pts | idx | out) >= SPU_LS_SIZE || keep + 1u > 1u) return 0;
    const uint32_t bytes = ((n + 3u) & ~3u) * 4u;
    if (out + bytes > SPU_LS_SIZE || idx + bytes > SPU_LS_SIZE || (out < idx + bytes && idx < out + bytes) || (out < plane + 16u && plane < out + bytes)) return 0;
    const __m256 p = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, plane))); const __m256i pb = spu_fc_big(p);
    if (!_mm256_testz_si256(pb, pb)) return 0;
    const __m256 px = _mm256_shuffle_ps(p, p, 0x00), py = _mm256_shuffle_ps(p, p, 0x55), pz = _mm256_shuffle_ps(p, p, 0xAA), pw = _mm256_shuffle_ps(p, p, 0xFF);
    /* Look first: once something is written there is no going back. */
    for (int write = 0; write < 2; write++)
        for (uint32_t i = 0; i < bytes; i += 32) {
            const int half = i + 16u >= bytes; uint32_t a[8];
            for (int k = 0; k < 8; k++) a[k] = pts + 16u * spu_fc_r32(ls, idx + i + 4u * (uint32_t)(half ? k & 3 : k));
            if (!write) {
                __m256i v = _mm256_loadu_si256((const __m256i*)a);
                v = _mm256_and_si256(v, _mm256_set1_epi32((int)(SPU_LS_MASK & ~15u))); _mm256_storeu_si256((__m256i*)a, v);
                __m256i b = _mm256_setzero_si256(); uint32_t over = 0;
                for (int k = 0; k < 8; k += 2) {
                    b = _mm256_or_si256(b, spu_fc_big(_mm256_castsi256_ps(spu_fc_swap(_mm256_inserti128_si256(_mm256_castsi128_si256(
                        _mm_loadu_si128((const __m128i*)(ls + a[k]))), _mm_loadu_si128((const __m128i*)(ls + a[k + 1])), 1)))));
                    over |= (a[k] - out < bytes) | (a[k + 1] - out < bytes);
                }
                if (over || !_mm256_testz_si256(b, b)) return 0;
                continue;
            }
            for (int k = 0; k < 8; k++) a[k] &= SPU_LS_MASK & ~15u;
            __m256 x, y, z, r; spu_fc_rows(ls, a, 0, &x, &y, &z, &r);
            const __m256 d = _mm256_add_ps(_mm256_fmadd_ps(z, pz, _mm256_fmadd_ps(y, py, _mm256_mul_ps(x, px))), pw);
            const __m256i one = _mm256_srli_epi32(_mm256_castps_si256(_mm256_cmp_ps(d, r, _CMP_GT_OQ)), 31);
            if (half) {
                const __m128i old = _mm_and_si128(spu_fc_quad(ls, out + i), _mm_set1_epi32((int)keep));
                _mm_storeu_si128((__m128i*)(ls + out + i), _mm256_castsi256_si128(spu_fc_swap(_mm256_castsi128_si256(_mm_add_epi32(old, _mm256_castsi256_si128(one))))));
            } else {
                const __m256i old = _mm256_and_si256(spu_fc_swap(_mm256_loadu_si256((const __m256i*)(ls + out + i))), _mm256_set1_epi32((int)keep));
                _mm256_storeu_si256((__m256i*)(ls + out + i), spu_fc_swap(_mm256_add_epi32(old, one)));
            }
        }
    return 1;
}

/* LS 0x7DC8: keep the items whose count passes; every item but the last. */
SPU_FC void spu_fc_compact(uint8_t* ls, u128 in, u128 out, u128 cnt, u128 want, u128 gt, u128 inv,
                           u128* kept, u128* next, u128* at, u128* c, u128* left)
{
    uint32_t n = left->_u32[0], k = kept->_u32[0], i = next->_u32[0];
    if (n < 2u || n > 8192u || i != 1u || k || ((in._u32[0] | out._u32[0] | cnt._u32[0]) & 3u)) return;
    const uint32_t ai = in._u32[0], ao = out._u32[0], ac = cnt._u32[0], g = gt._u32[0], v = inv._u32[0];
    const int32_t w = want._s32[0];
    uint32_t have = c->_u32[0];
    for (; n > 1u; n--, i++) {
        const uint32_t is_gt = 0u - (uint32_t)((int32_t)have > w), is_eq = 0u - (uint32_t)((int32_t)have == w);
        const uint32_t drop = (((is_eq & ~g) | (is_gt & g)) ^ v) & 1u;
        spu_fc_w32(ls, ao + 4u * k, spu_fc_r32(ls, ai + 4u * (i - 1u)));
        k += 1u - drop;
        have = spu_fc_r32(ls, ac + 4u * i);
    }
    for (int q = 0; q < 4; q++) { kept->_u32[q] = k; next->_u32[q] = i; at->_u32[q] = ai + 4u * (i - 1u); c->_u32[q] = have; left->_u32[q] = 1u; }
}

/* LS 0xA5A0: drop the boxes that lie wholly inside an occluder; every box but the last. */
static inline void spu_fc_boxes(uint8_t* ls, uint32_t volume, uint32_t planes, uint32_t quick, uint32_t boxes, uint32_t out,
                                uint32_t n, uint32_t tally, u128* in, u128* kept, u128* done)
{
    uint32_t i = done->_u32[0], k = kept->_u32[0], at = in->_u32[0], culled = 0;
    if (i + 1u >= n || n > 8192u || ((boxes | volume) & 15u) || ((at | out) & 3u) || planes > 17u ||
        ((tally & ~15u) < out + 4u * n && out < (tally & ~15u) + 16u)) return;
    __m256 X = _mm256_setzero_ps(), Y = X, Z = X, W = X;
    __m256 px[17], py[17], pz[17], pw[17]; __m256i big = _mm256_setzero_si256();
    for (uint32_t p = 0; p < (planes > 5u ? planes : 5u); p++) {
        const __m256 v = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, volume + 16u * p)));
        if (p < planes) big = _mm256_or_si256(big, spu_fc_big(v));
        px[p] = _mm256_shuffle_ps(v, v, 0x00); py[p] = _mm256_shuffle_ps(v, v, 0x55); pz[p] = _mm256_shuffle_ps(v, v, 0xAA); pw[p] = _mm256_shuffle_ps(v, v, 0xFF);
    }
    if (!_mm256_testz_si256(big, big)) return;
    if (quick) {
        __m128i q[8]; for (uint32_t p = 0; p < 8; p++) q[p] = p < 5 ? spu_fc_quad(ls, volume + 16u * p) : _mm_setzero_si128();
        spu_fc_soa(q, &X, &Y, &Z, &W);
    }
    const __m256 zero = _mm256_setzero_ps();
    for (; i + 1u < n; i++, at += 4u) {
        const uint32_t id = spu_fc_r32(ls, at), box = boxes + (id << 7);
        int seen = 0;
        if (quick) {
            const __m256 c = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, box))); const __m256i b = spu_fc_big(c);
            if (!_mm256_testz_si256(b, b)) break;
            const __m256 s = _mm256_fmadd_ps(_mm256_shuffle_ps(c, c, 0x55), Y, _mm256_mul_ps(_mm256_shuffle_ps(c, c, 0x00), X));
            const __m256 t = _mm256_fmadd_ps(_mm256_shuffle_ps(c, c, 0xFF), W, _mm256_mul_ps(_mm256_shuffle_ps(c, c, 0xAA), Z));
            seen = _mm256_movemask_ps(_mm256_cmp_ps(_mm256_add_ps(s, t), zero, _CMP_LT_OQ)) != 0;
        }
        if (!seen) {
            __m128i q[8]; __m256 x, y, z, w; for (uint32_t c = 0; c < 8; c++) q[c] = spu_fc_quad(ls, box + 16u * c);
            spu_fc_soa(q, &x, &y, &z, &w);
            const __m256i b = _mm256_or_si256(_mm256_or_si256(spu_fc_big(x), spu_fc_big(y)), _mm256_or_si256(spu_fc_big(z), spu_fc_big(w)));
            if (!_mm256_testz_si256(b, b)) break;
            for (uint32_t p = 0; p < planes && !seen; p++) {
                const __m256 s = _mm256_fmadd_ps(y, py[p], _mm256_mul_ps(x, px[p])), t = _mm256_fmadd_ps(w, pw[p], _mm256_mul_ps(z, pz[p]));
                seen = _mm256_movemask_ps(_mm256_cmp_ps(_mm256_add_ps(s, t), zero, _CMP_LT_OQ)) != 0;
            }
        }
        spu_fc_w32(ls, out + 4u * k, id);
        k += (uint32_t)seen; culled += (uint32_t)!seen;
    }
    if (culled) spu_fc_w32(ls, tally & ~15u, spu_fc_r32(ls, tally & ~15u) + culled);
    for (int q = 0; q < 4; q++) { done->_u32[q] = i; kept->_u32[q] = k; in->_u32[q] = at; }
}
SPU_FC int spu_fc_is(u128 v, uint32_t a, uint32_t b, uint32_t c) { return v._u32[0] == a && v._u32[1] == b && v._u32[2] == c; }
/* SPU results have no -0. */
SPU_FC __m256 spu_fc_pos0(__m256 v) { return _mm256_andnot_ps(_mm256_cmp_ps(v, _mm256_setzero_ps(), _CMP_EQ_OQ), v); }
/* frsqest and fi on eight normal, positive values (spu_helpers.h, four at a time). */
SPU_FC __m256 spu_fc_fi(__m256i x, __m256i est, __m256i e)
{
    const __m256i y = _mm256_and_si256(x, _mm256_set1_epi32(0x7FFFF)), b19 = _mm256_slli_epi32(_mm256_and_si256(_mm256_srli_epi32(est, 10), _mm256_set1_epi32(0x1FFF)), 19);
    const __m256i sy = _mm256_mullo_epi32(_mm256_and_si256(est, _mm256_set1_epi32(0x3FF)), y), big = _mm256_cmpeq_epi32(_mm256_max_epu32(b19, sy), b19);
    const __m256i d = _mm256_sub_epi32(b19, sy), m = _mm256_and_si256(_mm256_blendv_epi8(_mm256_srli_epi32(d, 8), _mm256_srli_epi32(d, 9), big), _mm256_set1_epi32(0x7FFFFF));
    return _mm256_castsi256_ps(_mm256_or_si256(_mm256_slli_epi32(_mm256_sub_epi32(e, _mm256_andnot_si256(big, _mm256_set1_epi32(1))), 23), m));
}
SPU_FC __m256i spu_fc_lut(const uint32_t* tbl, int rows, __m256i idx)
{
    const __m256i row = _mm256_srli_epi32(idx, 3); __m256i f = _mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i*)tbl), idx);
    for (int k = 1; k < rows; k++)
        f = _mm256_blendv_epi8(f, _mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i*)(tbl + 8 * k)), idx), _mm256_cmpeq_epi32(row, _mm256_set1_epi32(k)));
    return _mm256_and_si256(f, _mm256_set1_epi32(0x7FFFFF));
}
SPU_FC __m256 spu_fc_rcpe(__m256 v)            /* frest and fi */
{
    const __m256i x = _mm256_castps_si256(v), f = spu_fc_lut(spu_frest_fraction_lut, 4, _mm256_and_si256(_mm256_srli_epi32(x, 18), _mm256_set1_epi32(0x1F)));
    const __m256i e = _mm256_sub_epi32(_mm256_set1_epi32(253), _mm256_srli_epi32(x, 23));
    return spu_fc_fi(x, _mm256_or_si256(_mm256_slli_epi32(e, 23), f), e);
}
SPU_FC __m256 spu_fc_rsqrte(__m256 v)
{
    const __m256i x = _mm256_castps_si256(v), f = spu_fc_lut(spu_frsqest_fraction_lut, 8, _mm256_and_si256(_mm256_srli_epi32(x, 18), _mm256_set1_epi32(0x3F)));
    const __m256i e = _mm256_sub_epi32(_mm256_set1_epi32(190), _mm256_srli_epi32(_mm256_add_epi32(_mm256_srli_epi32(x, 23), _mm256_set1_epi32(1)), 1));
    return spu_fc_fi(x, _mm256_or_si256(_mm256_slli_epi32(e, 23), f), e);
}

/* LS 0xADD0: an object's bounding sphere from its own space into the world, and its scale (the length of the matrix's
 * longest axis: frsqest, fi and one Newton step); every object but the last. One was taken at a time, and the fourth
 * word of the matrix's rows, which nobody uses, holds something that sent most of the sums to the exact float path. */
static inline void spu_fc_place(uint8_t* ls, uint32_t mats, uint32_t balls, uint32_t out, uint32_t scales, uint32_t end,
                                u128 one, u128 half, u128 w, u128 take, u128 put, u128 cy, u128 cz, u128 cw, u128* list, u128* done)
{
    const uint32_t i0 = done->_u32[0], at = list->_u32[0], n = end - i0 - 1u;       /* the lifted loop does the last one */
    if (end <= i0 + 1u || n > 4096u || ((mats | balls | out) & 15u) || ((at | scales) & 3u) || at + 4u * n > SPU_LS_SIZE || at >= SPU_LS_SIZE) return;
    if (one._u32[0] != 0x3F800000u + (one._u32[0] & 1u) || half._u32[0] != 0x3F000000u || w._u32[0] != 0x3F800000u ||
        !spu_fc_is(take, 0x00010203u, 0x04050607u, 0x08090A0Bu) || !spu_fc_is(put, 0x10111213u, 0x14151617u, 0x18191A1Bu) || put._u32[3] != 0x00010203u ||
        !spu_fc_is(cy, 0x04050607u, 0x04050607u, 0x04050607u) || !spu_fc_is(cz, 0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu) ||
        !spu_fc_is(cw, 0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu)) return;
    uint32_t top = 0;
    for (uint32_t i = 0; i < n; i++) { const uint32_t v = spu_fc_r32(ls, at + 4u * i); top = v > top ? v : top; }
    if (top > 255u) return;
    const uint32_t a[5] = { mats, balls, at, out, scales }, len[5] = { 64u * (top + 1u), 16u * (top + 1u), 4u * n, 16u * (top + 1u), 4u * (top + 1u) };
    for (int k = 0; k < 5; k++) {
        if (a[k] >= SPU_LS_SIZE || a[k] + len[k] > SPU_LS_SIZE) return;
        for (int q = 3; q < 5; q++) if (q != k && a[k] < a[q] + len[q] && a[q] < a[k] + len[k]) return;     /* a result among what is read */
    }
    uint32_t i = 0;
    for (; i < n; i += 8u) {
        uint32_t id[8], m[8], b[8];
        for (uint32_t k = 0; k < 8u; k++) { id[k] = spu_fc_r32(ls, at + 4u * (i + k < n ? i + k : n - 1u)); m[k] = mats + (id[k] << 6); b[k] = balls + (id[k] << 4); }
        __m256 X0, X1, X2, Y0, Y1, Y2, Z0, Z1, Z2, T0, T1, T2, x, y, z, r, no;
        spu_fc_rows(ls, m, 0, &X0, &X1, &X2, &no); spu_fc_rows(ls, m, 16, &Y0, &Y1, &Y2, &no);
        spu_fc_rows(ls, m, 32, &Z0, &Z1, &Z2, &no); spu_fc_rows(ls, m, 48, &T0, &T1, &T2, &no); spu_fc_rows(ls, b, 0, &x, &y, &z, &r);
        const __m256 lx = _mm256_fmadd_ps(X2, X2, _mm256_fmadd_ps(X1, X1, _mm256_mul_ps(X0, X0)));
        const __m256 ly = _mm256_fmadd_ps(Y2, Y2, _mm256_fmadd_ps(Y1, Y1, _mm256_mul_ps(Y0, Y0)));
        const __m256 lz = _mm256_fmadd_ps(Z2, Z2, _mm256_fmadd_ps(Z1, Z1, _mm256_mul_ps(Z0, Z0)));
        const __m256 l = _mm256_max_ps(_mm256_max_ps(lx, ly), lz);
        /* Every value read is small enough for SPU and host floats to agree, the length also large enough. */
        const __m256i big = _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(spu_fc_big(lx), spu_fc_big(ly)), _mm256_or_si256(spu_fc_big(lz), spu_fc_big(T0))),
            _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(spu_fc_big(T1), spu_fc_big(T2)), _mm256_or_si256(spu_fc_big(x), spu_fc_big(y))),
                            _mm256_or_si256(_mm256_or_si256(spu_fc_big(z), spu_fc_big(r)), _mm256_cmpgt_epi32(_mm256_set1_epi32(0x2B800000), _mm256_castps_si256(l)))));
        if (!_mm256_testz_si256(big, big)) break;
        const __m256 px = spu_fc_pos0(_mm256_add_ps(_mm256_fmadd_ps(Z0, z, _mm256_mul_ps(X0, x)), _mm256_fmadd_ps(T0, _mm256_set1_ps(1.0f), _mm256_mul_ps(Y0, y))));
        const __m256 py = spu_fc_pos0(_mm256_add_ps(_mm256_fmadd_ps(Z1, z, _mm256_mul_ps(X1, x)), _mm256_fmadd_ps(T1, _mm256_set1_ps(1.0f), _mm256_mul_ps(Y1, y))));
        const __m256 pz = spu_fc_pos0(_mm256_add_ps(_mm256_fmadd_ps(Z2, z, _mm256_mul_ps(X2, x)), _mm256_fmadd_ps(T2, _mm256_set1_ps(1.0f), _mm256_mul_ps(Y2, y))));
        const __m256 e = spu_fc_rsqrte(l), g = _mm256_mul_ps(e, l);
        const __m256 s = _mm256_fmadd_ps(_mm256_fnmadd_ps(e, g, _mm256_castsi256_ps(_mm256_set1_epi32((int)one._u32[0]))), _mm256_mul_ps(g, _mm256_set1_ps(0.5f)), g);
        const __m256 pr = spu_fc_pos0(_mm256_mul_ps(r, s));
        const __m256 A = _mm256_unpacklo_ps(px, py), B = _mm256_unpackhi_ps(px, py), C = _mm256_unpacklo_ps(pz, pr), D = _mm256_unpackhi_ps(pz, pr);
        const __m256i q[4] = { spu_fc_swap(_mm256_castps_si256(_mm256_shuffle_ps(A, C, 0x44))), spu_fc_swap(_mm256_castps_si256(_mm256_shuffle_ps(A, C, 0xEE))),
                               spu_fc_swap(_mm256_castps_si256(_mm256_shuffle_ps(B, D, 0x44))), spu_fc_swap(_mm256_castps_si256(_mm256_shuffle_ps(B, D, 0xEE))) };
        uint32_t t[8]; _mm256_storeu_si256((__m256i*)t, spu_fc_swap(_mm256_castps_si256(s)));
        for (uint32_t k = 0; k < 4u; k++) {
            _mm_storeu_si128((__m128i*)(ls + out + (id[k] << 4)), _mm256_castsi256_si128(q[k]));
            _mm_storeu_si128((__m128i*)(ls + out + (id[k + 4u] << 4)), _mm256_extracti128_si256(q[k], 1));
        }
        for (uint32_t k = 0; k < 8u; k++) memcpy(ls + scales + (id[k] << 2), &t[k], 4);
    }
    if (i > n) i = n;
    for (int q = 0; q < 4; q++) { list->_u32[q] = at + 4u * i; done->_u32[q] = i0 + i; }
}
SPU_FC int spu_fc_room(uint32_t a) { return a < SPU_LS_SIZE - 0x240u; }       /* for all that is read of the structure at a */
SPU_FC int spu_fc_meet(uint32_t a, uint32_t la, uint32_t b, uint32_t lb) { return a < b + lb && b < a + la; }
/* The length of a vector of that square: frsqest, fi, one Newton step. */
SPU_FC __m256 spu_fc_root(__m256 v, __m256 one)
{
    const __m256 e = spu_fc_rsqrte(v), g = _mm256_mul_ps(e, v);
    return _mm256_fmadd_ps(_mm256_fnmadd_ps(e, g, one), _mm256_mul_ps(g, _mm256_set1_ps(0.5f)), g);
}

/* LS 0xA1C0: which level of detail an object gets, by its distance from the camera and the thresholds of its kind;
 * every object but the last, or up to one whose numbers the host cannot vouch for: the lifted loop does that one and
 * comes back here. A level k = 6..1 is taken when its threshold is not 0 and k <= most, or when
 * size * factor > (threshold / distance) * (scale * (k * 0.14 + 1)). */
static __attribute__((noinline, unused)) void spu_fc_lod(uint8_t* ls, uint32_t list, uint32_t obj, uint32_t cam, uint32_t end, uint32_t kinds, uint32_t balls,
                                                 uint32_t knobs, u128* done, u128* r2, u128* r7, u128* r8)
{
    uint32_t i = done->_u32[0];
    if (end < i + 2u || end > 8192u || ((obj | cam | kinds | balls | knobs) & 15u) || (list & 3u) || !spu_fc_room(obj) || !spu_fc_room(cam) || !spu_fc_room(knobs) || list >= SPU_LS_SIZE) return;
    const uint32_t scales = spu_fc_r32(ls, obj + 0x38u), out = spu_fc_r32(ls, obj + 0x20u);
    if (((scales | out) & 3u) || (scales | out | kinds | balls) >= SPU_LS_SIZE) return;
    const __m256 C = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, cam + 0x210u)));
    const __m256 cx = _mm256_shuffle_ps(C, C, 0x00), cy = _mm256_shuffle_ps(C, C, 0x55), cz = _mm256_shuffle_ps(C, C, 0xAA);
    uint32_t kb = spu_fc_r32(ls, knobs + 0x20u); float factor; memcpy(&factor, &kb, 4);
    const __m256i mq = _mm256_broadcastsi128_si256(spu_fc_quad(ls, cam + 0x20u)); const int32_t most = _mm256_extract_epi32(mq, 0);
    const __m256i level = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7), can = _mm256_xor_si256(_mm256_cmpgt_epi32(level, _mm256_set1_epi32(most)), _mm256_set1_epi32(-1));
    const __m256 per = _mm256_fmadd_ps(_mm256_cvtepi32_ps(level), _mm256_castsi256_ps(_mm256_set1_epi32(0x3E0F5C28)), _mm256_set1_ps(1.0f));
    const __m256i bigc = _mm256_or_si256(spu_fc_big(cx), _mm256_or_si256(spu_fc_big(cy), _mm256_or_si256(spu_fc_big(cz), spu_fc_big(_mm256_set1_ps(factor)))));
    if (!_mm256_testz_si256(bigc, bigc)) return;
    int last_k = -1, last_in = 0; uint32_t last_kind = 0;
    while (i + 1u < end) {
        uint32_t m = end - 1u - i, id[8], b[8], lo = ~0u, hi = 0; if (m > 8u) m = 8u;
        const uint32_t at = list + 4u * i; if (at + 4u * m > SPU_LS_SIZE) break;
        for (uint32_t k = 0; k < 8u; k++) {
            const uint32_t v = k < m ? spu_fc_r32(ls, at + 4u * k) : id[k - 1u];
            id[k] = v; b[k] = balls + (v << 4); lo = v < lo ? v : lo; hi = v > hi ? v : hi;
        }
        const uint32_t span = hi - lo + 1u, o = out + 4u * lo, ol = 4u * span;
        if (hi > 4095u || o + ol > SPU_LS_SIZE || balls + 16u * hi + 16u > SPU_LS_SIZE || scales + 4u * hi + 4u > SPU_LS_SIZE || kinds + 48u * hi + 48u > SPU_LS_SIZE ||
            spu_fc_meet(o, ol, balls + 16u * lo, 16u * span) || spu_fc_meet(o, ol, scales + 4u * lo, 4u * span) || spu_fc_meet(o, ol, kinds + 48u * lo, 48u * span) ||
            spu_fc_meet(o, ol, at, 4u * (end - i)) || spu_fc_meet(o, ol, obj, 0x40u) || spu_fc_meet(o, ol, cam, 0x220u) || spu_fc_meet(o, ol, knobs, 0x30u)) break;
        __m256 x, y, z, r; spu_fc_rows(ls, b, 0, &x, &y, &z, &r);
        const __m256 dx = _mm256_sub_ps(cx, x), dy = _mm256_sub_ps(cy, y), dz = _mm256_sub_ps(cz, z);
        const __m256 d2 = _mm256_fmadd_ps(dz, dz, _mm256_fmadd_ps(dy, dy, _mm256_mul_ps(dx, dx)));
        const __m256 d = _mm256_sub_ps(spu_fc_root(d2, _mm256_castsi256_ps(_mm256_set1_epi32(0x3F800001))), r);
        const __m256 far = _mm256_cmp_ps(d, _mm256_setzero_ps(), _CMP_GT_OQ);
        const __m256 e = spu_fc_rcpe(_mm256_blendv_ps(_mm256_set1_ps(1.0f), d, far)), inv = _mm256_fmadd_ps(_mm256_fnmadd_ps(e, d, _mm256_set1_ps(1.0f)), e, e);
        const __m256i odd = _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(spu_fc_big(x), spu_fc_big(y)), _mm256_or_si256(spu_fc_big(z), spu_fc_big(r))),
            _mm256_or_si256(_mm256_cmpgt_epi32(_mm256_set1_epi32(0x2B800000), _mm256_castps_si256(d2)),
                            _mm256_and_si256(_mm256_castps_si256(far), _mm256_cmpgt_epi32(_mm256_set1_epi32(0x30800000), _mm256_castps_si256(d)))));
        const unsigned bad = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(odd)), away = (unsigned)_mm256_movemask_ps(far);
        float near_[8]; _mm256_storeu_ps(near_, inv);
        uint32_t k = 0;
        for (; k < m && !(bad >> k & 1u); k++) {
            const uint32_t kind = kinds + 48u * id[k]; uint32_t got = 0;
            if (away >> k & 1u) {
                const __m256 t = _mm256_castsi256_ps(spu_fc_swap(_mm256_loadu_si256((const __m256i*)(ls + kind))));
                uint32_t sb = spu_fc_r32(ls, kind + 0x20u), cb = spu_fc_r32(ls, scales + 4u * id[k]); float size, scale; memcpy(&size, &sb, 4); memcpy(&scale, &cb, 4);
                const __m256i no = _mm256_or_si256(spu_fc_big(t), spu_fc_big(_mm256_setr_ps(size, scale, size, scale, size, scale, size, scale)));
                if (_mm256_movemask_ps(_mm256_castsi256_ps(no)) & 0x7E) break;
                const __m256 need = _mm256_mul_ps(_mm256_mul_ps(_mm256_set1_ps(near_[k]), t), _mm256_mul_ps(_mm256_set1_ps(scale), per));
                const __m256 yes = _mm256_or_ps(_mm256_cmp_ps(_mm256_mul_ps(_mm256_set1_ps(size), _mm256_set1_ps(factor)), need, _CMP_GT_OQ), _mm256_castsi256_ps(can));
                const unsigned q = (unsigned)_mm256_movemask_ps(_mm256_and_ps(yes, _mm256_cmp_ps(t, _mm256_setzero_ps(), _CMP_NEQ_OQ))) & 0x7Eu;
                got = q ? 31u - (unsigned)__builtin_clz(q) : 0u; last_k = (int)got; last_kind = kind; last_in = 0;
            } else if (most > 0) {
                if (most > 11) break;
                for (got = (uint32_t)most; got && !(spu_fc_r32(ls, kind + 4u * got) & 0x7F800000u); got--) ;
                last_in = 1;
            }
            spu_fc_w32(ls, out + 4u * id[k], got);
        }
        i += k;
        if (k < m) break;
    }
    /* What the lifted loop would leave in the registers it does not set for every object. */
    if (last_k >= 0) {
        const uint32_t k = last_k ? (uint32_t)last_k : 1u, a = last_kind + 4u * k;
        const u128 g = spu_rotqbyi(spu_rc_ls_read(ls, a), (int)(a & 15u)); *r2 = g;
        for (int q = 0; q < 4; q++) { r7->_u32[q] = k - 1u; r8->_u32[q] = (int32_t)k > (int32_t)spu_fc_r32(ls, cam + 0x20u + 4u * (uint32_t)q) ? ~0u : 0u; }
    }
    if (last_in) for (int q = 0; q < 4; q++) r7->_u32[q] = spu_fc_r32(ls, cam + 0x20u + 4u * (uint32_t)q) << 2;
    for (int q = 0; q < 4; q++) done->_u32[q] = i;
}

/* LS 0x9A60: drop the boxes that lie wholly inside one of several volumes (no corner in front of any of its planes);
 * every box but the last. */
static __attribute__((noinline, unused)) void spu_fc_apart(uint8_t* ls, uint32_t out, uint32_t obj, uint32_t end, uint32_t boxes, uint32_t volume, u128* in, u128* kept, u128* done)
{
    uint32_t i = done->_u32[0], k = kept->_u32[0], at = in->_u32[0];
    if (end < i + 2u || end > 8192u || ((obj | boxes | volume) & 15u) || ((at | out) & 3u) || !spu_fc_room(obj) || !spu_fc_room(volume) || (boxes | at | out) >= SPU_LS_SIZE || at + 4u * (end - i) > SPU_LS_SIZE || k > i) return;
    const uint32_t volumes = spu_fc_r32(ls, obj + 0xC0u), len = 4u * end; uint32_t planes[16], first[16], all = 0;
    if (volumes > 16u || out + len > SPU_LS_SIZE || spu_fc_meet(out, len, volume, volumes * 0x120u) || spu_fc_meet(out, len, obj + 0xC0u, 16u)) return;
    __m256 px[96], py[96], pz[96], pw[96]; __m256i big = _mm256_setzero_si256();
    for (uint32_t v = 0; v < volumes; v++) {
        const uint32_t a = volume + v * 0x120u; if (a + 0x120u > SPU_LS_SIZE) return;
        planes[v] = spu_fc_r32(ls, a + 0x110u); first[v] = all; if (!planes[v] || planes[v] > 17u || all + planes[v] > 96u) return;
        for (uint32_t p = 0; p < planes[v]; p++, all++) {
            const __m256 q = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, a + 16u * p)));
            big = _mm256_or_si256(big, spu_fc_big(q));
            px[all] = _mm256_shuffle_ps(q, q, 0x00); py[all] = _mm256_shuffle_ps(q, q, 0x55); pz[all] = _mm256_shuffle_ps(q, q, 0xAA); pw[all] = _mm256_shuffle_ps(q, q, 0xFF);
        }
    }
    if (!_mm256_testz_si256(big, big)) return;
    static const uint32_t corner[8] = { 0, 16, 32, 48, 64, 80, 96, 112 };
    if (!volumes) for (; i + 1u < end; i++, at += 4u, k++) spu_fc_w32(ls, out + 4u * k, spu_fc_r32(ls, at));
    for (; i + 1u < end; i++, at += 4u) {
        const uint32_t id = spu_fc_r32(ls, at), box = boxes + (id << 7);
        if (id > 2047u || box + 128u > SPU_LS_SIZE || spu_fc_meet(out, len, box, 128u)) break;
        __m256 x, y, z, w; spu_fc_rows(ls + box, corner, 0, &x, &y, &z, &w);
        const __m256i b = _mm256_or_si256(_mm256_or_si256(spu_fc_big(x), spu_fc_big(y)), spu_fc_big(z)); if (!_mm256_testz_si256(b, b)) break;
        uint32_t v = 0;
        for (; v < volumes; v++) {
            uint32_t p = first[v]; const uint32_t e = p + planes[v];
            for (; p < e; p++) {
                const __m256 s = _mm256_add_ps(_mm256_fmadd_ps(pz[p], z, _mm256_fmadd_ps(py[p], y, _mm256_mul_ps(px[p], x))), pw[p]);
                if (_mm256_movemask_ps(_mm256_cmp_ps(s, _mm256_setzero_ps(), _CMP_GT_OQ))) break;
            }
            if (p == e) break;                              /* inside this one */
        }
        spu_fc_w32(ls, out + 4u * k, id);
        k += v == volumes;
    }
    for (int q = 0; q < 4; q++) { in->_u32[q] = at; kept->_u32[q] = k; done->_u32[q] = i; }
}
/* LS 0xAC00: which objects are large enough on the screen to stay (every id is written to the list, the next one over it
 * if not), a flag for those that fade, and the depth of each for the sort; every object but the last, or up to one whose
 * numbers the host cannot vouch for. */
static __attribute__((noinline, unused)) void spu_fc_fade(uint8_t* ls, uint32_t out, uint32_t flags, uint32_t depths, uint32_t view, uint32_t knobs, uint32_t end,
    uint32_t levels, uint32_t balls, uint32_t kinds, uint32_t flip, u128 none, u128 wide, u128* in, u128* done, u128* kept)
{
    uint32_t i = done->_u32[0], n = kept->_u32[0], at = in->_u32[0];
    if (end < i + 2u || end > 8192u || n > i || ((view | knobs | balls | kinds) & 15u) || ((out | depths | levels | at) & 3u) || none._u32[0] || flip != 0x80000000u ||
        !spu_fc_room(view) || !spu_fc_room(knobs) || (balls | kinds | out | depths | levels | at | flags) >= SPU_LS_SIZE || out + 4u * end > SPU_LS_SIZE || at + 4u * (end - i) > SPU_LS_SIZE) return;
    if (out + 4u * n > at && spu_fc_meet(out, 4u * end, at, 4u * (end - i))) return;
    if (spu_fc_meet(out, 4u * end, view, 0x230u) || spu_fc_meet(out, 4u * end, knobs, 0x70u)) return;
    const __m256 P = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, view + 0x200u))), D = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, view + 0x160u)));
    u128 c; c._u32[0] = spu_fc_r32(ls, view + 0x220u); c._u32[1] = spu_fc_r32(ls, knobs); c._u32[2] = spu_fc_r32(ls, knobs + 0x10u); c._u32[3] = spu_fc_r32(ls, knobs + 0x60u);
    const __m256 C = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i*)c._u32)));
    const __m256 g = _mm256_mul_ps(_mm256_shuffle_ps(C, C, 0x00), _mm256_castsi256_ps(_mm256_set1_epi32((int)wide._u32[0])));
    const __m256 small = _mm256_shuffle_ps(C, C, 0x55), close = _mm256_shuffle_ps(C, C, 0xAA), fade = _mm256_shuffle_ps(C, C, 0xFF), sign = _mm256_set1_ps(-0.0f);
    const __m256i bigc = _mm256_or_si256(_mm256_or_si256(spu_fc_big(P), spu_fc_big(D)), _mm256_or_si256(spu_fc_big(C), _mm256_or_si256(spu_fc_big(g), spu_fc_big(_mm256_castsi256_ps(_mm256_set1_epi32((int)wide._u32[0]))))));
    if (!_mm256_testz_si256(bigc, bigc)) return;
    while (i + 1u < end) {
        uint32_t m = end - 1u - i, id[8], b[8], lo = ~0u, hi = 0; if (m > 8u) m = 8u;
        for (uint32_t k = 0; k < 8u; k++) {
            const uint32_t v = k < m ? spu_fc_r32(ls, at + 4u * k) : id[k - 1u];
            id[k] = v; b[k] = balls + (v << 4); lo = v < lo ? v : lo; hi = v > hi ? v : hi;
        }
        const uint32_t span = hi - lo + 1u, f = flags + lo, d = depths + 4u * lo;
        if (hi > 4095u || balls + 16u * hi + 16u > SPU_LS_SIZE || levels + 4u * hi + 4u > SPU_LS_SIZE || kinds + 48u * hi + 48u > SPU_LS_SIZE || d + 4u * span > SPU_LS_SIZE || f + span > SPU_LS_SIZE) break;
        int meet = spu_fc_meet(f, span, d, 4u * span);
        for (int q = 0; q < 3; q++) {
            const uint32_t o = q == 0 ? f : q == 1 ? d : out, l = q == 0 ? span : q == 1 ? 4u * span : 4u * end;
            meet |= spu_fc_meet(o, l, balls + 16u * lo, 16u * span) | spu_fc_meet(o, l, levels + 4u * lo, 4u * span) | spu_fc_meet(o, l, kinds + 48u * lo, 48u * span);
            if (q < 2) meet |= spu_fc_meet(o, l, out, 4u * end) | spu_fc_meet(o, l, at, 4u * (end - i)) | spu_fc_meet(o, l, view, 0x230u) | spu_fc_meet(o, l, knobs, 0x70u);
        }
        uint32_t t_[8], u_[8];
        for (uint32_t k = 0; k < 8u; k++) {
            const uint32_t kind = kinds + 48u * id[k], l = spu_fc_r32(ls, levels + 4u * id[k]); if (l > 11u) { meet = 1; break; }
            t_[k] = spu_fc_r32(ls, kind + 4u * l); u_[k] = spu_fc_r32(ls, kind + 0x24u);
        }
        if (meet) break;
        __m256 x, y, z, r; spu_fc_rows(ls, b, 0, &x, &y, &z, &r);
        const __m256 t = _mm256_loadu_ps((const float*)t_), u = _mm256_loadu_ps((const float*)u_);
        const __m256 w = spu_fc_pos0(_mm256_add_ps(_mm256_fmadd_ps(z, _mm256_shuffle_ps(P, P, 0xAA), _mm256_fmadd_ps(y, _mm256_shuffle_ps(P, P, 0x55), _mm256_mul_ps(x, _mm256_shuffle_ps(P, P, 0x00)))), _mm256_shuffle_ps(P, P, 0xFF)));
        const __m256 mag = _mm256_andnot_ps(sign, w);
        const __m256i odd = _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(spu_fc_big(x), spu_fc_big(y)), _mm256_or_si256(spu_fc_big(z), spu_fc_big(r))),
            _mm256_or_si256(_mm256_or_si256(spu_fc_big(t), spu_fc_big(u)), _mm256_cmpgt_epi32(_mm256_set1_epi32(0x30800000), _mm256_castps_si256(mag))));
        const unsigned bad = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(odd));
        const __m256 e = _mm256_or_ps(_mm256_and_ps(sign, w), spu_fc_rcpe(_mm256_blendv_ps(mag, _mm256_set1_ps(1.0f), _mm256_castsi256_ps(odd))));
        const __m256 q0 = _mm256_mul_ps(t, e), seen = _mm256_mul_ps(_mm256_fmadd_ps(_mm256_fnmadd_ps(q0, w, t), e, q0), g);
        const __m256 q1 = _mm256_mul_ps(r, e), size = _mm256_fmadd_ps(_mm256_fnmadd_ps(q1, w, r), e, q1);
        const __m256 front = _mm256_cmp_ps(w, _mm256_setzero_ps(), _CMP_GT_OQ);
        const __m256 drop = _mm256_blendv_ps(_mm256_cmp_ps(w, _mm256_xor_ps(r, sign), _CMP_NGT_UQ), _mm256_cmp_ps(_mm256_mul_ps(small, u), size, _CMP_GT_OQ), front);
        const __m256 sure = _mm256_blendv_ps(drop, _mm256_cmp_ps(close, size, _CMP_GT_OQ), front);
        const __m256 flag = _mm256_or_ps(sure, _mm256_cmp_ps(fade, _mm256_xor_ps(seen, _mm256_andnot_ps(front, sign)), _CMP_GT_OQ));
        const __m256 far = spu_fc_pos0(_mm256_add_ps(_mm256_fmadd_ps(z, _mm256_shuffle_ps(D, D, 0xAA), _mm256_fmadd_ps(y, _mm256_shuffle_ps(D, D, 0x55), _mm256_mul_ps(x, _mm256_shuffle_ps(D, D, 0x00)))), _mm256_shuffle_ps(D, D, 0xFF)));
        uint32_t depth[8]; _mm256_storeu_si256((__m256i*)depth, spu_fc_swap(_mm256_castps_si256(spu_fc_pos0(_mm256_sub_ps(_mm256_xor_ps(far, sign), r)))));
        const unsigned dm = (unsigned)_mm256_movemask_ps(drop), fm = (unsigned)_mm256_movemask_ps(flag);
        uint32_t k = 0;
        for (; k < m && !(bad >> k & 1u); k++) {
            spu_fc_w32(ls, out + 4u * n, id[k]);
            ls[flags + id[k]] = (uint8_t)(fm >> k & 1u);
            memcpy(ls + depths + 4u * id[k], &depth[k], 4);
            n += ~dm >> k & 1u;
        }
        i += k; at += 4u * k;
        if (k < m) break;
    }
    for (int q = 0; q < 4; q++) { in->_u32[q] = at; done->_u32[q] = i; kept->_u32[q] = n; }
}
/* The eight corners of an object's box (0x197D0: centre, three axes with their lengths): 0 if the host cannot vouch for it. */
static __attribute__((noinline, unused)) int spu_fc_corners(const uint8_t* ls, uint32_t self, __m256 at[3])
{
    const uint32_t box = 0x197D0u + (self << 6); __m128 a[4]; __m128i big = _mm_setzero_si128();
    for (uint32_t k = 0; k < 4u; k++) {
        const __m128 q = _mm_castsi128_ps(spu_fc_quad(ls, box + 16u * k));
        const __m128i no = _mm_cmpgt_epi32(_mm_and_si128(_mm_castps_si128(q), _mm_set1_epi32(0x7fffffff)), _mm_set1_epi32(SPU_FC_BIG));
        big = _mm_or_si128(big, k ? no : _mm_slli_si128(no, 4));              /* the centre's fourth word is not used */
        a[k] = k ? _mm_mul_ps(q, _mm_shuffle_ps(q, q, 0xFF)) : q;
    }
    if (!_mm_testz_si128(big, big)) return 0;
    const __m128 sum = _mm_add_ps(a[2], a[3]), dif = _mm_sub_ps(a[3], a[2]), lo = _mm_sub_ps(a[0], a[1]), hi = _mm_add_ps(a[0], a[1]);
    float s_[4], d_[4], l_[4], h_[4]; _mm_storeu_ps(s_, sum); _mm_storeu_ps(d_, dif); _mm_storeu_ps(l_, lo); _mm_storeu_ps(h_, hi);
    for (int k = 0; k < 3; k++)
        at[k] = _mm256_add_ps(_mm256_setr_ps(h_[k], l_[k], h_[k], l_[k], h_[k], l_[k], h_[k], l_[k]), _mm256_setr_ps(s_[k], s_[k], d_[k], d_[k], -d_[k], -d_[k], -s_[k], -s_[k]));
    return 1;
}

/* LS 0xCE30 of the occlusion job: goes past the occluders that do not hide the object: its sphere is behind some plane of
 * the volume (no more than minus the radius in front of it), or else some corner of its box is; also past the switched-off
 * ones and the object itself. The last one and the first that hides it stay for the lifted code. */
static __attribute__((noinline, unused)) void spu_fc_occluders(const uint8_t* ls, uint32_t self, uint32_t count, u128* index, u128* volume)
{
    uint32_t j = index->_u32[0], v = volume->_u32[0]; const uint32_t ball = 0x177D0u + (self << 4);
    if (j + 1u >= count || count > 512u || self > 512u || (v & 15u) || v >= SPU_LS_SIZE || v + 0x120u * (count - j) > SPU_LS_SIZE ||
        spu_fc_r32(ls, 0xF030u) != 0x00010203u || spu_fc_r32(ls, 0xF034u) != 0x04050607u || spu_fc_r32(ls, 0xF038u) != 0x08090A0Bu) return;
    const __m256 q = _mm256_castsi256_ps(_mm256_broadcastsi128_si256(spu_fc_quad(ls, ball)));
    const __m256i odd = spu_fc_big(q); if (!_mm256_testz_si256(odd, odd)) return;
    const __m256 X = _mm256_shuffle_ps(q, q, 0x00), Y = _mm256_shuffle_ps(q, q, 0x55), Z = _mm256_shuffle_ps(q, q, 0xAA), R = _mm256_xor_ps(_mm256_shuffle_ps(q, q, 0xFF), _mm256_set1_ps(-0.0f));
    const __m256i lane = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7); __m256 at8[3]; int have = 0;
    for (; j + 1u < count; j++, v += 0x120u) {
        if (j == self || !(spu_fc_r32(ls, v + 0x114u) & 0x7f800000u)) continue;
        const uint32_t n = spu_fc_r32(ls, v + 0x110u); if (!n || n > 8u) break;
        const uint32_t at[8] = { v, v + 0x10u, v + 0x20u, v + 0x30u, v + 0x40u, v + 0x50u, v + 0x60u, v + 0x70u };
        __m256 x, y, z, w; spu_fc_rows(ls, at, 0, &x, &y, &z, &w);
        const __m256i in = _mm256_cmpgt_epi32(_mm256_set1_epi32((int)n), lane);
        const __m256i big = _mm256_or_si256(_mm256_or_si256(spu_fc_big(x), spu_fc_big(y)), _mm256_or_si256(spu_fc_big(z), spu_fc_big(w)));
        if (!_mm256_testz_si256(big, in)) break;
        const __m256 d = _mm256_add_ps(_mm256_fmadd_ps(Z, z, _mm256_fmadd_ps(Y, y, _mm256_mul_ps(x, X))), w);
        if (!_mm256_testz_ps(_mm256_cmp_ps(R, d, _CMP_GT_OQ), _mm256_castsi256_ps(in))) continue;
        if (!have && !(have = spu_fc_corners(ls, self, at8))) break;
        /* the planes that cut the sphere first */
        const uint32_t all = (1u << n) - 1u, cut = all & (uint32_t)_mm256_movemask_ps(_mm256_cmp_ps(_mm256_xor_ps(R, _mm256_set1_ps(-0.0f)), d, _CMP_GT_OQ));
        float px[8], py[8], pz[8], pw[8]; _mm256_storeu_ps(px, x); _mm256_storeu_ps(py, y); _mm256_storeu_ps(pz, z); _mm256_storeu_ps(pw, w);
        int out = 0;
        for (int turn = 0; turn < 2 && !out; turn++)
            for (uint32_t m = turn ? all & ~cut : cut; m; m &= m - 1u) {
                const int k = __builtin_ctz(m);
                const __m256 c = _mm256_add_ps(_mm256_fmadd_ps(at8[1], _mm256_set1_ps(py[k]), _mm256_mul_ps(at8[0], _mm256_set1_ps(px[k]))),
                                               _mm256_add_ps(_mm256_mul_ps(at8[2], _mm256_set1_ps(pz[k])), _mm256_set1_ps(pw[k])));
                if (_mm256_movemask_ps(_mm256_cmp_ps(c, _mm256_setzero_ps(), _CMP_LT_OQ))) { out = 1; break; }
            }
        if (!out) break;
    }
    for (int k = 0; k < 4; k++) { index->_u32[k] = j; volume->_u32[k] = v; }
}
/* The job manager's search for the next job (LS 0x1CD0): every free SPU walks through the whole queue, 8 bytes a job in each of two
 * tables, to the first one that may start, a hundred thousand steps a second. Answers how many to pass over: none of them may
 * start, and the lifted loop still does at least one step, so all it leaves in registers comes from there. */
static inline __attribute__((unused)) uint32_t spu_fc_ready(const uint8_t* ls, uint32_t a, uint32_t b, uint32_t n, uint32_t i, uint32_t go, uint32_t owner, uint32_t want)
{
    const int32_t left = (int32_t)n - (int32_t)i;
    b += 0xEB0u;
    if (!go || left < 5 || left > 4096 || ((a | b) & 7u) || a > SPU_LS_SIZE || b > SPU_LS_SIZE || a + 8u * (uint32_t)left > SPU_LS_SIZE || b + 8u * (uint32_t)left > SPU_LS_SIZE) return 0;
    const __m256i turn = _mm256_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3, 12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3);
    const __m256i top = _mm256_set1_epi64x(0x80), on = _mm256_set1_epi64x(0x40000000), low = _mm256_set1_epi32(16383), least = _mm256_set1_epi32((int)(want >> 18));
    const __m256i who = _mm256_set1_epi32((int)owner), high = _mm256_set1_epi32(~15), none = _mm256_setzero_si256();
    uint32_t k = 0;
    for (; k + 4u < (uint32_t)left; k += 4u) {
        const __m256i A = _mm256_loadu_si256((const __m256i*)(ls + a + 8u * k)), B = _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(ls + b + 8u * k)), turn);
        /* each lane: the job is there (first word of A), it is waiting (of B) and has the priority; the owner in the second word of B */
        const __m256i no = _mm256_or_si256(_mm256_or_si256(_mm256_cmpeq_epi32(_mm256_and_si256(A, top), none), _mm256_cmpeq_epi32(_mm256_and_si256(B, on), none)),
                                           _mm256_cmpgt_epi32(least, _mm256_and_si256(_mm256_srli_epi32(B, 8), low)));
        const __m256i mine = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_xor_si256(B, who), high), none);
        const unsigned m = ~(unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(no)) & 0x55u & ((unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(mine)) >> 1);
        if (m) return k + ((unsigned)__builtin_ctz(m) >> 1);
    }
    return k;
}
/* LS 0x9880 of the occlusion job, all of it: a box (centre, then three axes with their lengths in the fourth word) through a
 * matrix; the axes get length 1 again and their new lengths. The matrix's fourth column goes only into the centre's fourth
 * word, which nobody uses, and is mostly no number. 0 = nothing done. */
static __attribute__((noinline, unused)) int spu_fc_axes(uint8_t* ls, uint32_t box, uint32_t mat)
{
    if (((box | mat) & 15u) || !spu_fc_room(box) || !spu_fc_room(mat) || spu_fc_r32(ls, 0xF030u) != 0x00010203u ||
        spu_fc_r32(ls, 0xF034u) != 0x04050607u || spu_fc_r32(ls, 0xF038u) != 0x08090A0Bu || spu_fc_r32(ls, 0xF03Cu) != 0x10111213u) return 0;
    const __m128 m0 = _mm_castsi128_ps(spu_fc_quad(ls, mat)), m1 = _mm_castsi128_ps(spu_fc_quad(ls, mat + 0x10u));
    const __m128 m2 = _mm_castsi128_ps(spu_fc_quad(ls, mat + 0x20u)), m3 = _mm_castsi128_ps(spu_fc_quad(ls, mat + 0x30u));
    __m128 a = _mm_castsi128_ps(spu_fc_quad(ls, box + 0x20u)), b = _mm_castsi128_ps(spu_fc_quad(ls, box + 0x10u)), c = _mm_castsi128_ps(spu_fc_quad(ls, box + 0x30u));
    __m128 p = _mm_castsi128_ps(spu_fc_quad(ls, box));
    const __m128i most = _mm_set1_epi32(SPU_FC_BIG), sign = _mm_set1_epi32(0x7fffffff);
#define SPU_FC_B(v) _mm_cmpgt_epi32(_mm_and_si128(_mm_castps_si128(v), sign), most)
    const __m128i three = _mm_or_si128(_mm_or_si128(_mm_or_si128(SPU_FC_B(m0), SPU_FC_B(m1)), _mm_or_si128(SPU_FC_B(m2), SPU_FC_B(m3))), SPU_FC_B(p));
    const __m128i whole = _mm_or_si128(SPU_FC_B(a), _mm_or_si128(SPU_FC_B(b), SPU_FC_B(c)));
#undef SPU_FC_B
    if (((unsigned)_mm_movemask_ps(_mm_castsi128_ps(three)) & 7u) | (unsigned)_mm_movemask_ps(_mm_castsi128_ps(whole))) return 0;
    a = _mm_mul_ps(a, _mm_shuffle_ps(a, a, 0xFF)); b = _mm_mul_ps(b, _mm_shuffle_ps(b, b, 0xFF)); c = _mm_mul_ps(c, _mm_shuffle_ps(c, c, 0xFF));
    const __m128 u0 = _mm_unpacklo_ps(a, b), u1 = _mm_unpacklo_ps(c, p), u2 = _mm_unpackhi_ps(a, b), u3 = _mm_unpackhi_ps(c, p);
    const __m128 x = _mm_movelh_ps(u0, u1), y = _mm_movehl_ps(u1, u0), z = _mm_movelh_ps(u2, u3), w = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
#define SPU_FC_C(i) _mm_add_ps(_mm_fmadd_ps(_mm_shuffle_ps(m2, m2, i * 0x55), z, _mm_mul_ps(_mm_shuffle_ps(m0, m0, i * 0x55), x)), \
                               _mm_fmadd_ps(_mm_shuffle_ps(m3, m3, i * 0x55), w, _mm_mul_ps(_mm_shuffle_ps(m1, m1, i * 0x55), y)))
    const __m128 rx = SPU_FC_C(0), ry = SPU_FC_C(1), rz = SPU_FC_C(2);
    const __m128 v = _mm_fmadd_ps(rz, rz, _mm_fmadd_ps(ry, ry, _mm_mul_ps(rx, rx))), none = _mm_cmpeq_ps(v, _mm_setzero_ps());
    const __m128i odd = _mm_or_si128(_mm_cmpgt_epi32(_mm_castps_si128(v), most), _mm_andnot_si128(_mm_castps_si128(none), _mm_cmpgt_epi32(_mm_set1_epi32(0x2B800000), _mm_castps_si128(v))));
    if (_mm_movemask_ps(_mm_castsi128_ps(odd)) & 7) return 0;
    const __m128 one = _mm_castsi128_ps(_mm_set1_epi32(0x3F800001)), sq = _mm_blendv_ps(v, _mm_set1_ps(1.0f), none);
    const __m128 l = _mm256_castps256_ps128(spu_fc_root(_mm256_castps128_ps256(sq), _mm256_castps128_ps256(one)));
    const __m128 e = _mm256_castps256_ps128(spu_fc_rcpe(_mm256_castps128_ps256(l))), f = _mm_fnmadd_ps(l, e, one);
    const __m128 tx = _mm_mul_ps(rx, e), ty = _mm_mul_ps(ry, e), tz = _mm_mul_ps(rz, e), len = _mm_andnot_ps(none, l);
    __m128 nx = _mm_blendv_ps(_mm_fmadd_ps(f, tx, tx), rx, none), ny = _mm_blendv_ps(_mm_fmadd_ps(f, ty, ty), ry, none), nz = _mm_blendv_ps(_mm_fmadd_ps(f, tz, tz), rz, none);
    float last;
    if (_mm_movemask_ps(_mm_castsi128_ps(three)) & 8) {
        u128 M0, M1, M2, M3, P; const u128 h = spu_il(0);
        _mm_storeu_ps((float*)M0._u32, m0); _mm_storeu_ps((float*)M1._u32, m1); _mm_storeu_ps((float*)M2._u32, m2); _mm_storeu_ps((float*)M3._u32, m3); _mm_storeu_ps((float*)P._u32, p);
        for (int k = 0; k < 4; k++) { M0._u32[k] = M0._u32[3]; M1._u32[k] = M1._u32[3]; M2._u32[k] = M2._u32[3]; M3._u32[k] = M3._u32[3]; }
        u128 X = h, Y = h, Z = h, W = h; X._u32[0] = P._u32[0]; Y._u32[0] = P._u32[1]; Z._u32[0] = P._u32[2]; W._u32[0] = 0x3F800000u;
        const u128 r = spu_fa(spu_fma(M2, Z, spu_fm(M0, X)), spu_fma(M3, W, spu_fm(M1, Y)));
        memcpy(&last, &r._u32[0], 4);
    } else last = _mm_cvtss_f32(_mm_shuffle_ps(SPU_FC_C(3), SPU_FC_C(3), 0xFF));
#undef SPU_FC_C
    /* the centre's lane keeps what it had before the lengths were made 1 */
    nx = _mm_blend_ps(nx, rx, 8); ny = _mm_blend_ps(ny, ry, 8); nz = _mm_blend_ps(nz, rz, 8);
    const __m128 nw = _mm_blend_ps(len, _mm_set1_ps(last), 8);
    const __m128 q0 = _mm_unpacklo_ps(nx, ny), q1 = _mm_unpackhi_ps(nx, ny), q2 = _mm_unpacklo_ps(nz, nw), q3 = _mm_unpackhi_ps(nz, nw);
    const __m128 o[4] = { _mm_movelh_ps(q0, q2), _mm_movehl_ps(q2, q0), _mm_movelh_ps(q1, q3), _mm_movehl_ps(q3, q1) };
    static const uint8_t to[4] = { 0x20, 0x10, 0x30, 0x00 };
    for (int k = 0; k < 4; k++) {
        const __m128 t = _mm_andnot_ps(_mm_cmpeq_ps(o[k], _mm_setzero_ps()), o[k]);
        _mm_storeu_si128((__m128i*)(ls + box + to[k]), _mm_shuffle_epi8(_mm_castps_si128(t), _mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3)));
    }
    return 1;
}
#define SPU_HAS_FAST_CULL 1
#else
#define SPU_HAS_FAST_CULL 0
#define spu_fc_spheres(...) 0
#define spu_fc_compact(...) ((void)0)
#define spu_fc_boxes(...) ((void)0)
#define spu_fc_place(...) ((void)0)
#define spu_fc_six(...) 0u
#define spu_fc_most(...) 0u
#define spu_fc_plane(...) 0
#define spu_fc_lod(...) ((void)0)
#define spu_fc_apart(...) ((void)0)
#define spu_fc_fade(...) ((void)0)
#define spu_fc_occluders(...) ((void)0)
#define spu_fc_axes(...) 0
#define spu_fc_ready(...) 0
#endif
#endif
