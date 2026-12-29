/* MotorStorm Apocalypse's texture blending job (dxtblend): two DXT1 blocks are unpacked, mixed and packed again.
 *
 * Whole blocks but the last of a piece (spu_fd_blend), and for that one the loops over its points and the unpacking, in AVX2; spu_regcache.py puts the calls in at the top of the lifted
 * functions (FAST_AT). Same operations, same results; before anything where that might not be so (negative or huge
 * numbers, denormals, tables that overlap or are not aligned) they return 0 and the lifted code does the block.
 * After spu_fast_cull.h, for its helpers. */
#ifndef SPU_FAST_DXT_H
#define SPU_FAST_DXT_H
#if defined(SPU_FLOAT_RZ_STATIC) && defined(__AVX2__) && defined(__FMA__)
/* +0, or an ordinary number up to 2^40. */
SPU_FC __m256i spu_fd_odd(__m256i v)
{
    const __m256i small = _mm256_andnot_si256(_mm256_cmpeq_epi32(v, _mm256_setzero_si256()), _mm256_cmpgt_epi32(_mm256_set1_epi32(0x00800000), v));
    return _mm256_or_si256(small, _mm256_cmpgt_epi32(v, _mm256_set1_epi32(SPU_FC_BIG)));      /* a negative one is "small" */
}
/* LS 0x4030: the least of 1.0 and the sixteen points, the greatest of 0.0 and them, each word for itself. */
SPU_FC int spu_fd_range(uint8_t* ls, uint32_t pts, uint32_t lo, uint32_t hi)
{
    if (((pts | lo | hi) & 15u) || pts > SPU_LS_SIZE - 256u || lo > SPU_LS_SIZE - 16u || hi > SPU_LS_SIZE - 16u ||
        lo == hi || lo - pts < 256u || hi - pts < 256u) return 0;
    __m256i a = _mm256_set1_epi32(0x3F800000), b = _mm256_setzero_si256(), odd = b;
    for (uint32_t i = 0; i < 256u; i += 32u) {
        const __m256i v = spu_fc_swap(_mm256_loadu_si256((const __m256i*)(ls + pts + i)));
        odd = _mm256_or_si256(odd, spu_fd_odd(v));
        a = _mm256_min_epi32(a, v); b = _mm256_max_epi32(b, v);           /* of such numbers the bits compare like the values */
    }
    if (!_mm256_testz_si256(odd, odd)) return 0;
    const __m128i order = _mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3);
    _mm_storeu_si128((__m128i*)(ls + lo), _mm_shuffle_epi8(_mm_min_epi32(_mm256_castsi256_si128(a), _mm256_extracti128_si256(a, 1)), order));
    _mm_storeu_si128((__m128i*)(ls + hi), _mm_shuffle_epi8(_mm_max_epi32(_mm256_castsi256_si128(b), _mm256_extracti128_si256(b, 1)), order));
    return 1;
}
/* Eight bits to every second of sixteen. (The modules are compiled without BMI2.) */
SPU_FC uint32_t spu_fd_apart(uint32_t b) { b = (b | b << 4) & 0x0F0Fu; b = (b | b << 2) & 0x3333u; return (b | b << 1) & 0x5555u; }
/* LS 0x4250: which of the four colours from lo to hi is nearest to each point, two bits each, the first point lowest.
 * The lifted code has the same in all four words of $3, each for another order of adding up; its callers read the first. */
SPU_FC int spu_fd_pick(const uint8_t* ls, uint32_t pts, uint32_t lo, uint32_t hi, u128* result)
{
    if (((pts | lo | hi) & 15u) || pts > SPU_LS_SIZE - 256u || lo > SPU_LS_SIZE - 16u || hi > SPU_LS_SIZE - 16u) return 0;
    const __m128 a = _mm_castsi128_ps(spu_fc_quad(ls, lo)), b = _mm_castsi128_ps(spu_fc_quad(ls, hi)), d = _mm_sub_ps(b, a);
    __m256i odd = spu_fd_odd(_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_castps_si128(a)), _mm_castps_si128(b), 1));
    const __m128 c[4] = { a, b, _mm_fmadd_ps(d, _mm_castsi128_ps(_mm_set1_epi32(0x3EAAAAAA)), a),
                          _mm_fmadd_ps(d, _mm_castsi128_ps(_mm_set1_epi32(0x3F2AAAAA)), a) };
    const __m256 sign = _mm256_castsi256_ps(_mm256_set1_epi32((int)0x80000000u));
    uint32_t r = 0;
    for (uint32_t i = 0; i < 2u; i++) {
        __m128i q[8]; __m256 x, y, z, w, s[4];
        for (uint32_t k = 0; k < 8u; k++) q[k] = spu_fc_quad(ls, pts + 128u * i + 16u * k);
        spu_fc_soa(q, &x, &y, &z, &w);
        odd = _mm256_or_si256(odd, _mm256_or_si256(spu_fd_odd(_mm256_castps_si256(x)), _mm256_or_si256(spu_fd_odd(_mm256_castps_si256(y)), spu_fd_odd(_mm256_castps_si256(z)))));
        for (int k = 0; k < 4; k++) {
            const __m256 e = _mm256_broadcast_ps(&c[k]);
            const __m256 u = _mm256_andnot_ps(sign, _mm256_sub_ps(_mm256_shuffle_ps(e, e, 0x00), x));
            const __m256 v = _mm256_andnot_ps(sign, _mm256_sub_ps(_mm256_shuffle_ps(e, e, 0x55), y));
            const __m256 t = _mm256_andnot_ps(sign, _mm256_sub_ps(_mm256_shuffle_ps(e, e, 0xAA), z));
            s[k] = _mm256_add_ps(_mm256_add_ps(u, v), t);
        }
        const __m256 b13 = _mm256_cmp_ps(s[1], s[2], _CMP_GT_OQ), a13 = _mm256_cmp_ps(s[0], s[2], _CMP_GT_OQ);
        const __m256 b23 = _mm256_cmp_ps(s[1], s[3], _CMP_GT_OQ), a23 = _mm256_cmp_ps(s[0], s[3], _CMP_GT_OQ);
        const uint32_t up = (uint32_t)_mm256_movemask_ps(_mm256_or_ps(_mm256_and_ps(a23, b23), _mm256_and_ps(b13, a13)));
        const uint32_t dn = (uint32_t)_mm256_movemask_ps(_mm256_and_ps(b13, _mm256_cmp_ps(s[3], s[2], _CMP_GT_OQ)));
        r |= (spu_fd_apart(up) << 1 | spu_fd_apart(dn)) << (16u * i);
    }
    if (!_mm256_testz_si256(odd, odd)) return 0;
    for (int k = 0; k < 4; k++) result->_u32[k] = r;
    return 1;
}
/* LS 0x4358: a DXT1 block at `from` to sixteen points at `to`. `sp` is $1; the frame below it, with both palettes (four
 * colours, or three and a black one), is left as the SPU code leaves it. `scale` holds 1/31, 1/63, 1/31. */
SPU_FC int spu_fd_unpack(uint8_t* ls, u128 sp, uint32_t from, uint32_t to, uint32_t scale)
{
    const uint32_t top = sp._u32[0], base = top - 160u;
    if ((from & 7u) || ((to | top) & 15u) || from > SPU_LS_SIZE - 8u || to > SPU_LS_SIZE - 256u || top > SPU_LS_SIZE || top < 0x4000u ||
        to - base < 160u || base - to < 256u || from - base < 160u || base - from < 8u || from - to < 256u || to - from < 8u ||
        scale - base < 160u || scale - to < 256u) return 0;
    const __m128 k = _mm_castsi128_ps(spu_fc_quad(ls, scale));
    const __m256i odd = spu_fd_odd(_mm256_broadcastsi128_si256(_mm_castps_si128(k)));
    if (!_mm256_testz_si256(odd, odd)) return 0;
    const uint32_t a = ls[from] | (uint32_t)ls[from + 1u] << 8, b = ls[from + 2u] | (uint32_t)ls[from + 3u] << 8;
    const __m128i order = _mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3);
    const __m128 p = _mm_mul_ps(_mm_cvtepi32_ps(_mm_set_epi32(0, (int)(a & 31u), (int)(a >> 5 & 63u), (int)(a >> 11))), k);
    const __m128 q = _mm_mul_ps(_mm_cvtepi32_ps(_mm_set_epi32(0, (int)(b & 31u), (int)(b >> 5 & 63u), (int)(b >> 11))), k);
    const __m128 d = _mm_sub_ps(q, p);
#define SPU_FD_PUT(at, v) _mm_storeu_si128((__m128i*)(ls + base + (at)), _mm_shuffle_epi8(_mm_castps_si128(v), order))
#define SPU_FD_MIX(f) _mm_fmadd_ps(d, _mm_castsi128_ps(_mm_set1_epi32(f)), p)
    for (uint32_t i = 0; i < 4u; i++) spu_fc_w32(ls, base + 4u * i, sp._u32[i]);
    SPU_FD_PUT(0x20, p); SPU_FD_PUT(0x30, q); SPU_FD_PUT(0x40, SPU_FD_MIX(0x3EAAAAAA)); SPU_FD_PUT(0x50, SPU_FD_MIX(0x3F2AAAAA));
    SPU_FD_PUT(0x60, p); SPU_FD_PUT(0x70, q); SPU_FD_PUT(0x80, SPU_FD_MIX(0x3F000000)); SPU_FD_PUT(0x90, _mm_setzero_ps());
#undef SPU_FD_PUT
#undef SPU_FD_MIX
    const uint8_t* const colours = ls + base + (a > b ? 0x20u : 0x60u);
    __m128i c[4];
    for (uint32_t i = 0; i < 4u; i++) c[i] = _mm_loadu_si128((const __m128i*)(colours + 16u * i));
    uint32_t w = spu_fc_r32(ls, from + 4u);
    for (uint32_t i = 0; i < 256u; i += 16u, w >>= 2) _mm_storeu_si128((__m128i*)(ls + to + i), c[w & 3u]);
    return 1;
}
/* LS 0x4A18: all blocks of a piece of texture but the last, each (b - a) * t + a, packed again. Returns how many it did. The last one
 * goes through the lifted code, which leaves its tables of points and its stack frame the way they would be. */
static __attribute__((noinline, unused)) uint32_t spu_fd_blend(uint8_t* ls, uint32_t sp, uint32_t from_a, uint32_t from_b, uint32_t to, uint32_t share, uint32_t blocks)
{
    if (blocks < 2u || blocks > 0x4000u || ((from_a | from_b | to) & 7u) || (sp & 15u) || sp >= SPU_LS_SIZE - 0x100u || sp < 0x5C00u) return 0;
    const uint32_t n = blocks - 1u, len = 8u * blocks, key = share & (SPU_LS_MASK & ~15u);
#define SPU_FD_APART(p, lp, q, lq) ((p) >= (q) + (lq) || (q) >= (p) + (lp))
    if (from_a > SPU_LS_SIZE - len || from_b > SPU_LS_SIZE - len || to > SPU_LS_SIZE - len || !(to == from_a || SPU_FD_APART(to, len, from_a, len)) ||
        !(to == from_b || SPU_FD_APART(to, len, from_b, len))) return 0;
    const uint32_t mine[3] = { from_a, from_b, to };             /* none of it among the job's constants, tables and stack */
    for (int k = 0; k < 3; k++) if (!SPU_FD_APART(mine[k], len, 0x4000u, 0x1800u) || !SPU_FD_APART(mine[k], len, sp - 0x400u, 0x500u)) return 0;
    if (!SPU_FD_APART(to, len, key, 16u) || !SPU_FD_APART(key, 16u, 0x54F0u, 0x300u) || !SPU_FD_APART(key, 16u, sp - 0x400u, 0x440u)) return 0;
#undef SPU_FD_APART
    const uint32_t tb = spu_fc_r32(ls, key);
    const __m128i kq = spu_fc_quad(ls, 0x54F0u); const __m256i kk = _mm256_broadcastsi128_si256(kq), odd = spu_fd_odd(kk);
    if (tb > 0x3F800000u || (tb && tb < 0x00800000u) || !_mm256_testz_si256(odd, odd) || !_mm256_testz_si256(_mm256_cmpgt_epi32(kk, _mm256_set1_epi32(0x3F800000)), _mm256_set1_epi32(-1))) return 0;
#define SPU_FD_C(w) _mm256_castsi256_ps(_mm256_set1_epi32((int)(w)))
    const __m256 k = _mm256_castsi256_ps(kk), t = SPU_FD_C(tb), one = SPU_FD_C(0x3F800000u), sign = SPU_FD_C(0x80000000u), third = SPU_FD_C(0x3EAAAAAAu), two = SPU_FD_C(0x3F2AAAAAu);
    const __m256i down = _mm256_setr_epi32(11, 5, 0, 0, 11, 5, 0, 0), bits = _mm256_setr_epi32(31, 63, 31, 0, 31, 63, 31, 0);
    const __m256i turn[2] = { _mm256_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14), _mm256_setr_epi32(16, 18, 20, 22, 24, 26, 28, 30) }, low = _mm256_set1_epi32(3), high = _mm256_set1_epi32(4);
    for (uint32_t i = 0; i < 8u * n; i += 8u) {
        const uint8_t *const a = ls + from_a + i, *const b = ls + from_b + i; uint16_t c[4];
        memcpy(c, a, 4); memcpy(c + 2, b, 4);
        /* both palettes, a's in the lower halves: four colours, or three and black */
        const __m256i c0 = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_set1_epi32(c[0])), _mm_set1_epi32(c[2]), 1);
        const __m256i c1 = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_set1_epi32(c[1])), _mm_set1_epi32(c[3]), 1);
        const __m256 four = _mm256_castsi256_ps(_mm256_cmpgt_epi32(c0, c1));
        const __m256 p = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srlv_epi32(c0, down), bits)), k);
        const __m256 q = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srlv_epi32(c1, down), bits)), k), d = _mm256_sub_ps(q, p);
        const __m256 r = _mm256_fmadd_ps(d, _mm256_blendv_ps(SPU_FD_C(0x3F000000u), third, four), p), s = _mm256_and_ps(_mm256_fmadd_ps(d, two, p), four);
        const __m256 l0 = _mm256_unpacklo_ps(p, q), l1 = _mm256_unpacklo_ps(r, s), h0 = _mm256_unpackhi_ps(p, q), h1 = _mm256_unpackhi_ps(r, s);
        const __m256 pal[3] = { _mm256_shuffle_ps(l0, l1, 0x44), _mm256_shuffle_ps(l0, l1, 0xEE), _mm256_shuffle_ps(h0, h1, 0x44) };
        /* the sixteen points of the mixture, and their bounds */
        const __m256i wa = _mm256_set1_epi32((int)spu_fc_r32(ls, from_a + i + 4u)), wb = _mm256_set1_epi32((int)spu_fc_r32(ls, from_b + i + 4u));
        __m256 v[3][2], lo[3], hi[3];
        for (int h = 0; h < 2; h++) {
            const __m256i ia = _mm256_and_si256(_mm256_srlv_epi32(wa, turn[h]), low), ib = _mm256_or_si256(_mm256_and_si256(_mm256_srlv_epi32(wb, turn[h]), low), high);
            for (int x = 0; x < 3; x++) { const __m256 av = _mm256_permutevar8x32_ps(pal[x], ia); v[x][h] = _mm256_fmadd_ps(_mm256_sub_ps(_mm256_permutevar8x32_ps(pal[x], ib), av), t, av); }
        }
        for (int x = 0; x < 3; x++) {
            __m256 m = _mm256_min_ps(v[x][0], v[x][1]), g = _mm256_max_ps(v[x][0], v[x][1]);
            m = _mm256_min_ps(m, _mm256_permute2f128_ps(m, m, 1)); g = _mm256_max_ps(g, _mm256_permute2f128_ps(g, g, 1));
            m = _mm256_min_ps(m, _mm256_shuffle_ps(m, m, 0x4E)); g = _mm256_max_ps(g, _mm256_shuffle_ps(g, g, 0x4E));
            lo[x] = _mm256_min_ps(_mm256_min_ps(m, _mm256_shuffle_ps(m, m, 0xB1)), one); hi[x] = _mm256_max_ps(_mm256_max_ps(g, _mm256_shuffle_ps(g, g, 0xB1)), _mm256_setzero_ps());
        }
#define SPU_FD_INT(v, by) ((uint32_t)_mm_cvttss_si32(_mm_mul_ss(_mm256_castps256_ps128(v), _mm_set_ss(by))))
        const uint32_t L = SPU_FD_INT(lo[0], 31.0f) << 11 | SPU_FD_INT(lo[1], 63.0f) << 5 | SPU_FD_INT(lo[2], 31.0f);
        const uint32_t H = SPU_FD_INT(hi[0], 31.0f) << 11 | SPU_FD_INT(hi[1], 63.0f) << 5 | SPU_FD_INT(hi[2], 31.0f);
#undef SPU_FD_INT
        /* the nearest of the four colours from lo to hi, for each point: spu_fd_pick */
        __m256 e[3][4]; uint32_t w = 0;
        for (int x = 0; x < 3; x++) { const __m256 g = _mm256_sub_ps(hi[x], lo[x]); e[x][0] = lo[x]; e[x][1] = hi[x]; e[x][2] = _mm256_fmadd_ps(g, third, lo[x]); e[x][3] = _mm256_fmadd_ps(g, two, lo[x]); }
        for (int h = 0; h < 2; h++) {
            __m256 f[4];
            for (int j = 0; j < 4; j++)
                f[j] = _mm256_add_ps(_mm256_add_ps(_mm256_andnot_ps(sign, _mm256_sub_ps(e[0][j], v[0][h])), _mm256_andnot_ps(sign, _mm256_sub_ps(e[1][j], v[1][h]))),
                                     _mm256_andnot_ps(sign, _mm256_sub_ps(e[2][j], v[2][h])));
            const __m256 b13 = _mm256_cmp_ps(f[1], f[2], _CMP_GT_OQ), a13 = _mm256_cmp_ps(f[0], f[2], _CMP_GT_OQ);
            const __m256 b23 = _mm256_cmp_ps(f[1], f[3], _CMP_GT_OQ), a23 = _mm256_cmp_ps(f[0], f[3], _CMP_GT_OQ);
            const uint32_t up = (uint32_t)_mm256_movemask_ps(_mm256_or_ps(_mm256_and_ps(a23, b23), _mm256_and_ps(b13, a13)));
            const uint32_t dn = (uint32_t)_mm256_movemask_ps(_mm256_and_ps(b13, _mm256_cmp_ps(f[3], f[2], _CMP_GT_OQ)));
            w |= (spu_fd_apart(up) << 1 | spu_fd_apart(dn)) << (16 * h);
        }
        const uint16_t o[2] = { (uint16_t)(L != H ? H : L | 1u), (uint16_t)(L != H ? L : L & ~1u) };     /* the first one is the greater */
        w = __builtin_bswap32(w); memcpy(ls + to + i, o, 4); memcpy(ls + to + i + 4u, &w, 4);
    }
#undef SPU_FD_C
    spu_fc_w32(ls, sp + 0x20u, from_a + 8u * n); spu_fc_w32(ls, sp + 0x30u, from_b + 8u * n);
    return n;
}
#else
#define spu_fd_unpack(...) 0
#define spu_fd_range(...) 0
#define spu_fd_pick(...) 0
#endif
#endif
