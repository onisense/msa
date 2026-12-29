/* MultiStream's mixer (msngSPURS_MP3), as MotorStorm Apocalypse uses it: a third of its time went into the loop that brings a voice to its pitch.
 * After spu_fast_cull.h, for SPU_FC. Compared with the lifted code in tools/dev/spu_diff/pitch.c. */
#ifndef SPU_FAST_SOUND_H
#define SPU_FAST_SOUND_H
#if defined(__AVX2__) && !defined(SPU_RC_TEST)
/* LS 0xBFAC: 16 samples a turn, each a cubic through the four stored samples round its place in the voice: the same sums in the same order. All turns
 * but the last, which stays the lifted code's and leaves the registers as they were. p0..p3 are the places of 16 samples, step what they go on by. */
SPU_FC uint32_t spu_fx_pitch(uint8_t* ls, uint32_t from, uint32_t tab, uint32_t out, int32_t turns, u128* p0, u128* p1, u128* p2, u128* p3, u128 step,
                             u128 half, u128 k2, u128 k3, u128 k64, u128 k65)
{
    if (turns < 3 || turns > 1024) return 0;
    const int32_t n = turns - 1;
    static const uint32_t want[4][4] = { { 0x08090A0Bu, 0x0C0D0E0Fu, 0x18191A1Bu, 0x1C1D1E1Fu }, { 0x00010203u, 0x04050607u, 0x10111213u, 0x14151617u }, 
                                           { 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu }, { 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u } };
    if (memcmp(&k2, want[0], 16) || memcmp(&k3, want[1], 16) || memcmp(&k64, want[2], 16) || memcmp(&k65, want[3], 16) || half._u32[0] != 0x3F000000u) return 0;
    from &= ~15u; out &= ~15u; tab &= ~15u;
    if (tab + 128u > SPU_LS_SIZE) return 0;
    for (uint32_t i = 0; i < 8; i++)                        /* four samples from the i-th of eight on, into the high halves of four words */
        for (uint32_t w = 0; w < 4; w++) if (spu_fc_r32(ls, tab + 16u * i + 4u * w) != (((2u * (i + w)) << 24 | (2u * (i + w) + 1u) << 16) | 0x8080u)) return 0;
    /* where it will read: the places go one way only */
    float lo = p0->_f32[0], hi = lo;
    for (int i = 0; i < 4; i++) {
        const float a = p0->_f32[i], s = step._f32[i], b = a + s * (4.0f * (float)turns);
        if (!(a > -1e6f && a < 1e6f && b > -1e6f && b < 1e6f)) return 0;
        lo = a < lo ? a : lo; lo = b < lo ? b : lo; hi = a > hi ? a : hi; hi = b > hi ? b : hi;
    }
    const int64_t first = (int64_t)from + 2 * (int64_t)lo - 64, end = (int64_t)from + 2 * (int64_t)hi + 64;
    const uint32_t oend = out + 64u * (uint32_t)n;
    if (first < 0 || end > SPU_LS_SIZE || oend > SPU_LS_SIZE || (first < oend && out < end) || (tab < oend && out < tab + 128u)) return 0;
    const __m128 st = _mm_loadu_ps(step._f32);
    __m128 a = _mm_loadu_ps(p0->_f32), b = _mm_loadu_ps(p1->_f32), c = _mm_loadu_ps(p2->_f32), d = _mm_loadu_ps(p3->_f32);
    const __m256i words = _mm256_setr_epi8(1,0, 9,8, 3,2, 11,10, 5,4, 13,12, 7,6, 15,14, 1,0, 9,8, 3,2, 11,10, 5,4, 13,12, 7,6, 15,14);
    const __m256i swap = _mm256_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12, 3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12);
    const __m256 one = _mm256_set1_ps(1.0f / 32768.0f), hf = _mm256_set1_ps(0.5f);
    const uint8_t* const v = ls + from;
    uint8_t* o = ls + out;
    for (int32_t t = 0; t < n; t++, o += 64) {
        const __m256 place[2] = { _mm256_set_m128(b, a), _mm256_set_m128(d, c) };
        a = _mm_add_ps(d, st); b = _mm_add_ps(a, st); c = _mm_add_ps(b, st); d = _mm_add_ps(c, st);
        for (int h = 0; h < 2; h++) {
            const __m256i at = _mm256_cvttps_epi32(place[h]);
            const __m256 f = _mm256_sub_ps(place[h], _mm256_cvtepi32_ps(at));
            int32_t k[8] __attribute__((aligned(32))); _mm256_store_si256((__m256i*)k, at);
#define SPU_FX_2(i, j) _mm_loadh_pi(_mm_castsi128_ps(_mm_loadl_epi64((const __m128i*)(v + 2 * (int64_t)k[i]))), (const __m64*)(v + 2 * (int64_t)k[j]))
            /* places 0 1 | 4 5 and 2 3 | 6 7; then by sample: s0 s0 s1 s1 s2 s2 s3 s3 */
            const __m256i x = _mm256_shuffle_epi8(_mm256_castps_si256(_mm256_set_m128(SPU_FX_2(4, 5), SPU_FX_2(0, 1))), words);
            const __m256i y = _mm256_shuffle_epi8(_mm256_castps_si256(_mm256_set_m128(SPU_FX_2(6, 7), SPU_FX_2(2, 3))), words);
#undef SPU_FX_2
            const __m256i l = _mm256_unpacklo_epi32(x, y), g = _mm256_unpackhi_epi32(x, y);        /* s0 x4 s1 x4 | ..; s2 x4 s3 x4 | .. */
            const __m256i z = _mm256_setzero_si256();
#define SPU_FX_S(q) _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srai_epi32(q, 16)), one)
            const __m256 s0 = SPU_FX_S(_mm256_unpacklo_epi16(z, l)), s1 = SPU_FX_S(_mm256_unpackhi_epi16(z, l));
            const __m256 s2 = SPU_FX_S(_mm256_unpacklo_epi16(z, g)), s3 = SPU_FX_S(_mm256_unpackhi_epi16(z, g));
#undef SPU_FX_S
            const __m256 m0 = _mm256_mul_ps(_mm256_sub_ps(s2, s0), hf), e = _mm256_sub_ps(s1, s2), u = _mm256_add_ps(m0, e);
            const __m256 w = _mm256_fmadd_ps(_mm256_sub_ps(s3, s1), hf, _mm256_add_ps(e, u));
            const __m256 q = _mm256_fmadd_ps(f, _mm256_fmsub_ps(f, w, _mm256_add_ps(u, w)), m0);
            _mm256_storeu_si256((__m256i*)(o + 32 * h), _mm256_shuffle_epi8(_mm256_castps_si256(_mm256_fmadd_ps(f, q, s1)), swap));
        }
    }
    _mm_storeu_ps(p0->_f32, a); _mm_storeu_ps(p1->_f32, b); _mm_storeu_ps(p2->_f32, c); _mm_storeu_ps(p3->_f32, d);
    return (uint32_t)n;
}
#else
#define spu_fx_pitch(...) 0u
#endif
#endif
