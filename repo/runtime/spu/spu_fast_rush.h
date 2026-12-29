/* MotorStorm Apocalypse's flying dust and rubbish round the camera (screenrush): LS 0x5968 moves one piece (32 bytes: place; life left, how fast it
 * goes, how much of it is to be seen, how fast it flies), puts it back into the box in front of the camera when it has left it, and works out how
 * far it is faded; LS 0x6040 calls it for each of some 2600, several times a picture. Here eight at a time, with the same
 * operations in the same order and the same results. The last piece is left to the lifted loop, and so is everything
 * from the first eight on that hold numbers the host cannot vouch for. After spu_fast_cull.h and spu_fast_squash.h, for their helpers. */
#ifndef SPU_FAST_RUSH_H
#define SPU_FAST_RUSH_H
#if defined(SPU_FLOAT_RZ_STATIC) && defined(__AVX2__) && defined(__FMA__)
#define SPU_FR_C(w) _mm256_castsi256_ps(_mm256_set1_epi32((int)(w)))
/* SPU code's fmodf(v, 1) */
SPU_FC __m256 spu_fr_rest(__m256 v)
{
    const __m256 sign = SPU_FR_C(0x80000000u), a = _mm256_mul_ps(v, SPU_FR_C(0x3F7FF800u)), r = _mm256_fmadd_ps(a, SPU_FR_C(0x39002000u), a);
    const __m256 m = _mm256_andnot_ps(sign, v), m2 = _mm256_add_ps(m, m), far = _mm256_andnot_ps(sign, r); const __m256i k = _mm256_cvttps_epi32(far), i1 = _mm256_set1_epi32(1);
    const __m256 k0 = _mm256_cvtepi32_ps(k), kp = _mm256_cvtepi32_ps(_mm256_add_epi32(k, i1)), km = _mm256_cvtepi32_ps(_mm256_sub_epi32(k, i1));
    const __m256 w = _mm256_blendv_ps(k0, km, _mm256_cmp_ps(m, _mm256_sub_ps(m2, k0), _CMP_GT_OQ));
    const __m256 n = _mm256_blendv_ps(kp, w, _mm256_cmp_ps(m, _mm256_sub_ps(m2, kp), _CMP_GT_OQ));
    return _mm256_and_ps(_mm256_sub_ps(v, _mm256_or_ps(n, _mm256_and_ps(r, sign))), _mm256_cmp_ps(SPU_FR_C(0x49800000u), far, _CMP_GT_OQ));
}
/* 3 x^2 - 2 x^3 */
SPU_FC __m256 spu_fr_ease(__m256 x)
{
    const __m256 q = _mm256_mul_ps(x, x);
    return _mm256_fmadd_ps(_mm256_mul_ps(q, _mm256_set1_ps(-2.0f)), x, _mm256_mul_ps(q, _mm256_set1_ps(3.0f)));
}
/* 1 / v the way the SPU code goes about it: the estimate, and what is to be done with it is up to the caller */
SPU_FC u128 spu_fr_inv(u128 v) { return spu_fi(v, spu_frest(v)); }
SPU_FC __m256 spu_fr_w(u128 v, int k) { return _mm256_set1_ps(v._f32[k]); }
/* a row-vector times a matrix: ((m2 z) + m0 x) + ((m3 w) + m1 y), three columns of it */
SPU_FC void spu_fr_by(const u128* m, __m256 x, __m256 y, __m256 z, __m256* out)
{
    for (int c = 0; c < 3; c++)
        out[c] = _mm256_add_ps(_mm256_fmadd_ps(spu_fr_w(m[2], c), z, _mm256_mul_ps(spu_fr_w(m[0], c), x)), _mm256_fmadd_ps(spu_fr_w(m[3], c), _mm256_set1_ps(1.0f), _mm256_mul_ps(spu_fr_w(m[1], c), y)));
}
/* Returns how many pieces were done, from the first on. */
static __attribute__((noinline, unused)) uint32_t spu_fr_rush(uint8_t* ls, uint32_t sp, uint32_t at, uint32_t done, uint32_t job, uint32_t back, uint32_t wind, uint32_t size, uint32_t corner)
{
    if (((at | job | back | wind | size | corner | sp) & 15u) || job >= SPU_LS_SIZE - 0x210u || (job < sp + 0x40u && sp + 0x30u < job + 0x210u) || (back < sp + 0x40u && sp + 0x30u < back + 64u) || back >= SPU_LS_SIZE - 64u || (wind | size | corner) >= SPU_LS_SIZE || sp < 0x100u || sp >= SPU_LS_SIZE - 64u) return 0;
    const uint32_t all = spu_fc_r32(ls, job + 0x1D0u);
    if (all < done + 9u || all > 8192u || at >= SPU_LS_SIZE || at + 32u * (all - done) > SPU_LS_SIZE) return 0;
    const uint32_t end = at + 32u * (all - done), from[6] = { job, back, wind, size, corner, sp - 0x40u }, len[6] = { 0x210u, 64u, 16u, 16u, 16u, 0x80u };
    for (int k = 0; k < 6; k++) if (at < from[k] + len[k] && from[k] < end) return 0;
    int32_t gone = (int32_t)spu_fc_r32(ls, sp + 0x20u);
    if (gone < 0 || gone > 0x40000000) return 0;                                      /* below 0, one that leaves the box goes for good */
    if (spu_fc_r32(ls, 0x68F0u) != 0x00010203u || spu_fc_r32(ls, 0x68F4u) != 0x04050607u || spu_fc_r32(ls, 0x68F8u) != 0x08090A0Bu) return 0;
    u128 to[4], fro[4]; int big = 0;
    memcpy(ls + sp + 0x30u, ls + job + 0x140u, 16);                                   /* as the loop does before each call; the wind is read from there */
    for (uint32_t k = 0; k < 4u; k++) { to[k] = spu_rc_ls_read(ls, job + 16u * k); fro[k] = spu_rc_ls_read(ls, back + 16u * k); }
    const u128 vel = spu_rc_ls_read(ls, wind), wide = spu_rc_ls_read(ls, size), low = spu_rc_ls_read(ls, corner), knob = spu_rc_ls_read(ls, job + 0x1D0u);
    for (int c = 0; c < 3; c++) for (int k = 0; k < 11; k++) {
        const uint32_t w = (k < 4 ? to[k] : k < 8 ? fro[k - 4] : k == 8 ? vel : k == 9 ? wide : low)._u32[c] & 0x7FFFFFFFu; big |= w > (uint32_t)SPU_FC_BIG;
    }
    big |= (knob._u32[1] & 0x7FFFFFFFu) > (uint32_t)SPU_FC_BIG || (knob._u32[3] & 0x7FFFFFFFu) > (uint32_t)SPU_FC_BIG;
    /* one over the box's sides, and over the depths across which it fades, near and far */
    const u128 inv = spu_fr_inv(wide), fix = spu_fnms_l(wide, inv, spu_fs_all(0x3F800001u), 7), fade = spu_fs_all(knob._u32[3]), z0 = spu_fs_all(low._u32[2]), z1 = spu_fa_l(z0, spu_fs_all(wide._u32[2]), 1);
    const u128 dn = spu_fs_l(spu_fa_l(z0, spu_fa_l(fade, fade, 1), 1), z0, 1), df = spu_fs_l(spu_fs_l(z1, fade, 1), z1, 1), in = spu_fr_inv(dn), jf = spu_fr_inv(df);
    for (int c = 0; c < 3; c++) big |= !spu_fs_plain(inv._u32[c]) || !spu_fs_plain(fix._u32[c]);
    big |= !spu_fs_plain(dn._u32[0]) || !spu_fs_plain(df._u32[0]) || !spu_fs_plain(in._u32[0]) || !spu_fs_plain(jf._u32[0]) || !spu_fs_plain(z1._u32[0]);
    if (big) return 0;
    const __m256 zero = _mm256_setzero_ps(), one = _mm256_set1_ps(1.0f), three = _mm256_set1_ps(3.0f), dt = spu_fr_w(knob, 1);
    const uint32_t n = (all - done - 1u) & ~7u; uint32_t i = 0;
    for (; i < n; i += 8u, at += 256u) {
        __m128i a[8], b[8]; __m256 p[3], pw, life, rate, seen, speed;
        for (uint32_t k = 0; k < 8u; k++) b[k] = spu_fc_quad(ls, at + 32u * k + 16u);
        spu_fc_soa(b, &life, &rate, &seen, &speed);
        const __m256i ob = spu_fc_big(life);
        if (!_mm256_testz_si256(ob, ob)) break;
        const __m256 was = _mm256_cmp_ps(life, zero, _CMP_GT_OQ); const uint32_t mw = (uint32_t)_mm256_movemask_ps(was);
        if (!mw) continue;
        for (uint32_t k = 0; k < 8u; k++) a[k] = spu_fc_quad(ls, at + 32u * k);
        spu_fc_soa(a, &p[0], &p[1], &p[2], &pw);
        const __m256i odd = _mm256_and_si256(_mm256_castps_si256(was), _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(spu_fc_big(p[0]), spu_fc_big(p[1])), spu_fc_big(p[2])), _mm256_or_si256(spu_fc_big(rate), spu_fc_big(speed))));
        if (!_mm256_testz_si256(odd, odd)) break;
        const __m256 left = _mm256_fnmadd_ps(rate, dt, life), is = _mm256_and_ps(was, _mm256_cmp_ps(left, zero, _CMP_GT_OQ));
        const uint32_t mi = (uint32_t)_mm256_movemask_ps(is);
        /* moved, and where that is in the box: 0 to 1 */
        __m256 q[3], u[3];
        for (int c = 0; c < 3; c++) q[c] = _mm256_fmadd_ps(_mm256_mul_ps(spu_fr_w(vel, c), speed), dt, p[c]);
        spu_fr_by(to, q[0], q[1], q[2], u);
        __m256i out = _mm256_or_si256(_mm256_or_si256(spu_fc_big(q[0]), spu_fc_big(q[1])), spu_fc_big(q[2]));
        for (int c = 0; c < 3; c++) {
            const __m256 f = _mm256_mul_ps(_mm256_sub_ps(u[c], spu_fr_w(low, c)), spu_fr_w(inv, c)), v = _mm256_fmadd_ps(spu_fr_w(fix, c), f, f);
            out = _mm256_or_si256(out, _mm256_or_si256(spu_fc_big(f), spu_fc_big(v)));
            const __m256 in_box = _mm256_add_ps(spu_fr_rest(v), _mm256_and_ps(_mm256_cmp_ps(zero, v, _CMP_GT_OQ), one));
            u[c] = _mm256_fmadd_ps(in_box, spu_fr_w(wide, c), spu_fr_w(low, c));
        }
        if (!_mm256_testz_si256(out, _mm256_castps_si256(was))) break;
        gone += __builtin_popcount(mw & ~mi);
        spu_fr_by(fro, u[0], u[1], u[2], q);
        /* faded in and out over its life, and with the depth at both ends of the box */
        const __m256 young = spu_fr_ease(_mm256_min_ps(_mm256_mul_ps(left, three), one)), old = spu_fr_ease(_mm256_min_ps(_mm256_fmadd_ps(left, _mm256_set1_ps(-3.0f), three), one));
        const __m256 age = _mm256_blendv_ps(young, old, _mm256_cmp_ps(left, _mm256_set1_ps(0.5f), _CMP_GT_OQ));
        const __m256 en = _mm256_sub_ps(u[2], spu_fr_w(z0, 0)), ef = _mm256_sub_ps(u[2], spu_fr_w(z1, 0)), tn = _mm256_mul_ps(en, spu_fr_w(in, 0)), tf = _mm256_mul_ps(ef, spu_fr_w(jf, 0));
        const __m256 cn = _mm256_max_ps(_mm256_min_ps(_mm256_fmadd_ps(_mm256_fnmadd_ps(tn, spu_fr_w(dn, 0), en), spu_fr_w(in, 0), tn), one), zero);
        const __m256 cf = _mm256_max_ps(_mm256_min_ps(_mm256_fmadd_ps(_mm256_fnmadd_ps(tf, spu_fr_w(df, 0), ef), spu_fr_w(jf, 0), tf), one), zero);
        const __m256 show = _mm256_mul_ps(spu_fr_ease(cf), _mm256_mul_ps(age, spu_fr_ease(cn)));
        /* back in place: a piece whose time was up keeps all but its life, one that had none all of it */
        for (int c = 0; c < 3; c++) q[c] = _mm256_blendv_ps(p[c], spu_fc_pos0(q[c]), is);
        const __m256 nl = _mm256_blendv_ps(life, spu_fc_pos0(left), was), ns = _mm256_blendv_ps(seen, spu_fc_pos0(show), is);
        const __m256 v[2][4] = { { q[0], q[1], q[2], pw }, { nl, rate, ns, speed } };
        for (uint32_t h = 0; h < 2u; h++) {
            const __m256 A = _mm256_unpacklo_ps(v[h][0], v[h][1]), B = _mm256_unpackhi_ps(v[h][0], v[h][1]), C = _mm256_unpacklo_ps(v[h][2], v[h][3]), D = _mm256_unpackhi_ps(v[h][2], v[h][3]);
            const __m256i r[4] = { spu_fc_swap(_mm256_castps_si256(_mm256_shuffle_ps(A, C, 0x44))), spu_fc_swap(_mm256_castps_si256(_mm256_shuffle_ps(A, C, 0xEE))),
                                   spu_fc_swap(_mm256_castps_si256(_mm256_shuffle_ps(B, D, 0x44))), spu_fc_swap(_mm256_castps_si256(_mm256_shuffle_ps(B, D, 0xEE))) };
            for (uint32_t k = 0; k < 4u; k++) {
                _mm_storeu_si128((__m128i*)(ls + at + 32u * k + 16u * h), _mm256_castsi256_si128(r[k]));
                _mm_storeu_si128((__m128i*)(ls + at + 32u * (k + 4u) + 16u * h), _mm256_extracti128_si256(r[k], 1));
            }
        }
    }
    spu_fc_w32(ls, sp + 0x20u, (uint32_t)gone);
    return i;
}
/* The emitters' random numbers (ProcessEmitters, LS 0x98DC): the 624 words of a Mersenne Twister from its seed, each from the one before.
 * Returns how many were done from at[i] on; the last is left to the lifted loop. */
static __attribute__((noinline, unused)) uint32_t spu_fr_seed(uint8_t* ls, uint32_t words, uint32_t i, uint32_t j, uint32_t times, uint32_t last)
{
    if ((words & 3u) || i != j || i < 1u || last > 4096u || i >= last || words >= SPU_LS_SIZE || words + 4u * (last + 1u) > SPU_LS_SIZE) return 0;
    uint32_t v = spu_fc_r32(ls, words + 4u * (i - 1u)), n = last - i;
    for (uint32_t k = 0; k < n; k++, i++) { v = (v ^ (v >> 30)) * times + i; spu_fc_w32(ls, words + 4u * i, v); }
    return n;
}
#undef SPU_FR_C
#endif
#endif
