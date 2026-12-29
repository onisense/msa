/* MotorStorm Apocalypse's grass and rubbish job (groundrushsquash): how far every blade is pushed over by the bodies driving past.
 *
 * LS 0x4CA8 goes over the blades, LS 0x4778 over all bodies (some eighty) for each. Most of what that does belongs to the body
 * alone: the line it has moved along since the picture before, that line's length and direction. And nearly every body
 * is further from the blade than it reaches, for which the lifted code works out a sine of pi, compares it with what is there
 * already and adds nothing. Here the bodies are made ready once and tried eight at a time.
 * Same operations in the same order, same results; a blade for which that might not be so (huge numbers) and all after it
 * are left to the lifted loop, and so is everything if the tables overlap. After spu_fast_cull.h, for its helpers. */
#ifndef SPU_FAST_SQUASH_H
#define SPU_FAST_SQUASH_H
#if defined(SPU_FLOAT_RZ_STATIC) && defined(__AVX2__) && defined(__FMA__)
#define SPU_FS_MOST 256u
typedef struct { __m256 e[3], v[3], w[3], lz, len, inv, ball; } spu_fs_eight;     /* end of the line, two directions of it, length twice, 1 / length, radius */
SPU_FC u128 spu_fs_all(uint32_t w) { return spu__x8_st(_mm_set1_epi32((int)w)); }
SPU_FC u128 spu_fs_dup(u128 v) { return spu_fs_all(v._u32[0]); }
SPU_FC u128 spu_fs_turn(u128 v, int n) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = v._u32[(i + n) & 3]; return r; }
SPU_FC float spu_fs_f(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
/* 0, or an ordinary number no larger than 2^40 */
SPU_FC int spu_fs_plain(uint32_t w) { const uint32_t m = w & 0x7FFFFFFFu; return !m || (m >= 0x00800000u && m <= (uint32_t)SPU_FC_BIG); }

/* The bodies: 0x4838's beginning. 0: numbers the host cannot vouch for. */
static __attribute__((noinline, unused)) int spu_fs_bodies(const uint8_t* ls, uint32_t list, uint32_t n, uint32_t back, spu_fs_eight* out)
{
    const u128 one1 = spu_fs_all(0x3F800001u), half = spu_fs_all(0x3F000000u), none = spu_fs_all(0);
    float f[13][8]; int ok = 1;
    memset(f, 0, sizeof f);
    for (uint32_t i = 0; i < n; i++) {
        const u128 a = spu_rc_ls_read(ls, list + 32u * i), b = spu_rc_ls_read(ls, list + 32u * i + 16u);
        u128 a1 = a; a1._u32[3] = 0x3F800000u;
        u128 e = spu_fnms_l(b, spu_fs_all(back), a1, 7);
        e = spu_fma_l(spu_fs_l(spu_fs_l(a1, spu_fs_all(0x3A83126Eu), 7), e, 7), spu_fs_all(a._u32[3]), e, 7);
        const u128 d = spu_fs_l(a1, e, 7), dy = spu_fs_all(d._u32[1]), dz = spu_fs_all(d._u32[2]);
        const u128 q = spu_fma_l(dz, dz, spu_fma_l(dy, dy, spu_fm_l(d, d, 1), 1), 1);
        const u128 g = spu_fi(q, spu_frsqest(q)), h = spu_fm_l(g, q, 1);
        const u128 len = spu_fma_l(spu_fnms_l(g, h, one1, 1), spu_fm_l(h, half, 1), h, 1);
        const int still = !spu_fcgt(q, none)._u32[0], none_long = !spu_fcgt(len, none)._u32[0];
        const u128 ln = spu_fs_dup(len), r = spu_fi(ln, spu_frest(ln)), p = spu_fm_l(d, r, 7);
        const u128 dir = none_long ? d : spu_fma_l(spu_fnms_l(ln, r, one1, 7), p, p, 7), way = still ? d : dir;
        const uint32_t v[13] = { e._u32[0], e._u32[1], e._u32[2], dir._u32[0], dir._u32[1], dir._u32[2], way._u32[0], way._u32[1], way._u32[2],
                                 still ? 0 : len._u32[0], still ? 0 : len._u32[0], still ? 0 : r._u32[0], b._u32[3] };
        for (int k = 0; k < 13; k++) { ok &= spu_fs_plain(v[k]); f[k][i & 7u] = spu_fs_f(v[k]); }
        if ((i & 7u) == 7u || i + 1u == n) {
            for (int k = 0; k < 13; k++) ((__m256*)&out[i >> 3])[k] = _mm256_loadu_ps(f[k]);
            memset(f, 0, sizeof f);
        }
    }
    return ok;
}
/* sin(pi * far / reach) of eight bodies, or sin(pi) where far >= reach. */
SPU_FC __m256 spu_fs_push(__m256 far2, __m256 reach)
{
#define SPU_FS_C(w) _mm256_castsi256_ps(_mm256_set1_epi32((int)(w)))
    const __m256 d = spu_fc_root(far2, SPU_FS_C(0x3F800001u)), r = spu_fc_rcpe(reach), near = _mm256_cmp_ps(reach, d, _CMP_GT_OQ);
    const __m256 q = _mm256_mul_ps(d, r), x = _mm256_mul_ps(_mm256_fmadd_ps(_mm256_fnmadd_ps(q, reach, d), r, q), SPU_FS_C(0x40490FCFu));
    const __m256 a = _mm256_blendv_ps(SPU_FS_C(0x40490FCFu), x, near), t = _mm256_mul_ps(a, SPU_FS_C(0x3F22F983u));
    const __m256i k = _mm256_cvttps_epi32(_mm256_add_ps(t, SPU_FS_C(0x3F000000u)));                          /* a >= 0 */
    const __m256 kf = _mm256_cvtepi32_ps(k), s = _mm256_fnmadd_ps(kf, SPU_FS_C(0x33A22168u), _mm256_fnmadd_ps(kf, SPU_FS_C(0x3FC90FD9u), a)), z = _mm256_mul_ps(s, s);
    const __m256 c = _mm256_fmadd_ps(_mm256_fmadd_ps(_mm256_fmadd_ps(z, SPU_FS_C(0xBAB24992u), SPU_FS_C(0x3D2AA035u)), z, SPU_FS_C(0xBEFFFFDFu)), z, SPU_FS_C(0x3F800000u));
    const __m256 o = _mm256_fmadd_ps(_mm256_fmadd_ps(_mm256_fmadd_ps(z, SPU_FS_C(0xB94C8C6Du), SPU_FS_C(0x3C088342u)), z, SPU_FS_C(0xBE2AAAA1u)), _mm256_mul_ps(z, s), s);
    const __m256 v = _mm256_blendv_ps(o, c, _mm256_castsi256_ps(_mm256_slli_epi32(k, 31)));
    return _mm256_xor_ps(v, _mm256_castsi256_ps(_mm256_slli_epi32(_mm256_srli_epi32(_mm256_and_si256(k, _mm256_set1_epi32(2)), 1), 31)));
#undef SPU_FS_C
}
/* Returns how many blades were done, from the first on. */
static __attribute__((noinline, unused)) uint32_t spu_fs_squash(uint8_t* ls, uint32_t sp, uint32_t blade, uint32_t out, uint32_t left, uint32_t bodies,
                                                                u128 scale, u128 y0, u128 x0, u128 yk, u128 xk, uint32_t tmp, u128 whole)
{
    const uint32_t list = spu_rc_ls_word(ls, sp + 0x30u), rows = spu_rc_ls_word(ls, sp + 0x40u), knobs = spu_rc_ls_word(ls, sp + 0x20u);
    if (!left || left > 4096u || !bodies || bodies > SPU_FS_MOST || ((sp | out | list | tmp) & 15u) || sp >= SPU_LS_SIZE - 0x80u || out >= SPU_LS_SIZE ||
        out + 16u * left > SPU_LS_SIZE || list >= SPU_LS_SIZE || list + 32u * bodies > SPU_LS_SIZE || tmp != sp + 0x60u || knobs >= SPU_LS_SIZE - 0x20u) return 0;
#define SPU_FS_MEET(a, la, b, lb) ((a) < (b) + (lb) && (b) < (a) + (la))
    if (SPU_FS_MEET(out, 16u * left, list, 32u * bodies) || SPU_FS_MEET(out, 16u * left, sp + 0x20u, 0x50u) || SPU_FS_MEET(out, 16u * left, knobs & ~15u, 0x20u) ||
        SPU_FS_MEET(tmp, 16u, list, 32u * bodies) || SPU_FS_MEET(tmp, 16u, knobs & ~15u, 0x20u)) return 0;
#undef SPU_FS_MEET
    spu_fs_eight body[SPU_FS_MOST / 8u]; const uint32_t groups = (bodies + 7u) >> 3;
    if (!spu_fs_bodies(ls, list, bodies, spu_rc_word(ls, knobs + 0x10u, knobs), body)) return 0;
    const u128 one1 = spu_fs_all(0x3F800001u), half = spu_fs_all(0x3F000000u), none = spu_fs_all(0);
    const __m256 far_push = spu_fs_push(_mm256_set1_ps(4.0f), _mm256_set1_ps(1.0f)); const float least = _mm256_cvtss_f32(far_push);
    const __m256 slack = _mm256_set1_ps(1.0f + 1.0f / 1024.0f);
    uint32_t n = 0;
    for (; n < left; n++, blade += 16u, out += 16u) {
        /* where it stands and how wide it is: 0x4CA8 */
        const u128 bx = spu_cuflt(spu_fs_all(spu_rc_word(ls, blade + 8u, blade + 21u) & 0xFFu), 155), by = spu_cuflt(spu_fs_all(spu_rc_word(ls, blade + 9u, blade + 22u) & 0xFFu), 155);
        u128 p = none;
        p._u32[0] = spu_fma_l(xk, spu_fm_l(bx, scale, 1), x0, 1)._u32[0]; p._u32[1] = spu_rc_word(ls, blade, blade);
        p._u32[2] = spu_fma_l(yk, spu_fm_l(by, scale, 1), y0, 1)._u32[0];
        const uint32_t row = ((spu_rc_word(ls, blade + 11u, blade + 24u) & 0xFFu) << 5) + rows;
        const u128 mix = spu_csflt(spu_fs_all(spu_rc_word(ls, blade + 15u, blade + 28u) & 0xFFu), 155);
        const u128 wide = spu_fma_l(mix, spu_fs_all(spu_rc_word(ls, row + 20u, row + 20u)), spu_fm_l(spu_fs_l(whole, mix, 1), spu_fs_all(spu_rc_word(ls, row + 0x10u, row)), 1), 1);
        const u128 was = spu_rc_ls_read(ls, out);
        if (!spu_fs_plain(p._u32[0]) || !spu_fs_plain(p._u32[1]) || !spu_fs_plain(p._u32[2]) || !spu_fs_plain(wide._u32[0]) || !spu_fs_plain(was._u32[3])) break;
        spu_rc_ls_write(ls, tmp, p);
        /* the bodies: 0x4838 */
        u128 lean = spu_fa(was, none), up = spu_fa_l(spu_fs_all(was._u32[1]), none, 1); float most = spu_fs_f(spu_fa_l(spu_fs_all(was._u32[3]), none, 1)._u32[0]);
        const __m256 px = _mm256_set1_ps(p._f32[0]), py = _mm256_set1_ps(p._f32[1]), pz = _mm256_set1_ps(p._f32[2]), pw = _mm256_set1_ps(wide._f32[0]);
        const __m256 zero = _mm256_setzero_ps(), one = _mm256_set1_ps(1.0f);
        for (uint32_t g = 0; g < groups; g++) {
            const spu_fs_eight* const b = &body[g];
            const __m256 dot = _mm256_fmadd_ps(b->v[2], _mm256_sub_ps(pz, b->e[2]), _mm256_fmadd_ps(b->v[1], _mm256_sub_ps(py, b->e[1]), _mm256_mul_ps(_mm256_sub_ps(px, b->e[0]), b->v[0])));
            const __m256 t0 = _mm256_mul_ps(dot, b->inv), t = _mm256_fmadd_ps(_mm256_fnmadd_ps(t0, b->len, dot), b->inv, t0), c = _mm256_max_ps(_mm256_min_ps(t, one), zero);
            const __m256 qx = _mm256_sub_ps(_mm256_fmadd_ps(_mm256_mul_ps(b->w[0], c), b->lz, b->e[0]), px), qy = _mm256_sub_ps(_mm256_fmadd_ps(_mm256_mul_ps(b->w[1], c), b->lz, b->e[1]), py);
            const __m256 qz = _mm256_sub_ps(_mm256_fmadd_ps(_mm256_mul_ps(b->w[2], c), b->lz, b->e[2]), pz);
            const __m256 far2 = _mm256_fmadd_ps(qz, qz, _mm256_fmadd_ps(qy, qy, _mm256_mul_ps(qx, qx))), reach = _mm256_mul_ps(_mm256_add_ps(b->ball, pw), _mm256_set1_ps(1.5f));
            const uint32_t here = bodies - 8u * g >= 8u ? 0xFFu : (1u << (bodies - 8u * g)) - 1u;
            const uint32_t away = (uint32_t)_mm256_movemask_ps(_mm256_cmp_ps(far2, _mm256_mul_ps(_mm256_mul_ps(reach, reach), slack), _CMP_GT_OQ));
            if (most >= least && !(here & ~away)) continue;                         /* sin(pi) is no more than there is */
            const __m256 push = spu_fs_push(far2, reach); float s[8]; _mm256_storeu_ps(s, push);
            for (uint32_t m = here & (uint32_t)_mm256_movemask_ps(_mm256_cmp_ps(push, _mm256_set1_ps(most), _CMP_GT_OQ)); m; m &= m - 1u) {
                const uint32_t k = (uint32_t)__builtin_ctz(m), at = list + 32u * (8u * g + k);
                if (!(s[k] > most)) continue;
                /* the way it is pushed: along with the body, or away from it */
                const u128 a = spu_rc_ls_read(ls, at), v = spu_rc_ls_read(ls, at + 16u), aw = spu_fs_all(a._u32[3]);
                u128 to = spu_fs(p, a); to._u32[1] = 0; to = spu_fma(spu_fs(to, v), aw, v);
                const u128 ty = spu_fs_all(to._u32[1]), tz = spu_fs_all(to._u32[2]), l2 = spu_fs_dup(spu_fma_l(tz, tz, spu_fma_l(ty, ty, spu_fm_l(to, to, 1), 1), 1));
                const u128 e = spu_fi(l2, spu_frsqest(l2)), f = spu_fma_l(spu_fnms_l(e, spu_fm_l(e, l2, 7), one1, 7), spu_fm_l(e, half, 7), e, 7);
                u128 unit = spu_fm_l(to, f, 7); unit._u32[3] = to._u32[3];
                if (!spu_fcgt(l2, none)._u32[0]) unit = to;
                u128 sine, old; sine = spu_fs_all(0); old = sine; memcpy(&sine._u32[0], &s[k], 4); memcpy(&old._u32[0], &most, 4);
                u128 by_it = spu_fm(unit, spu_fs_dup(sine)); by_it._u32[1] = 0;
                const u128 more = spu_fs_l(sine, old, 1);
                up = spu_fnms_l(aw, more, up, 1); lean = spu_fma(by_it, spu_fs_dup(more), lean);
                most = spu_fs_f(spu_fa_l(old, more, 1)._u32[0]);
            }
        }
        /* 0x4AE0: made one long, with the two numbers put back in */
        const u128 ly = spu_fs_all(lean._u32[1]), lz = spu_fs_all(lean._u32[2]), l2 = spu_fs_dup(spu_fma_l(lz, lz, spu_fma_l(ly, ly, spu_fm_l(lean, lean, 1), 1), 1));
        const u128 e = spu_fi(l2, spu_frsqest(l2)), f = spu_fma_l(spu_fnms_l(e, spu_fm_l(e, l2, 7), one1, 7), spu_fm_l(e, half, 7), e, 7);
        u128 r = spu_fm_l(lean, f, 7);
        if (!spu_fcgt(l2, none)._u32[0]) r = lean;
        r._u32[1] = up._u32[0]; memcpy(&r._u32[3], &most, 4);
        if (most > spu_fs_f(0x3F666666u)) r._u32[3] = 0x3F666666u;
        spu_rc_ls_write(ls, out, r);
    }
    return n;
}
/* 0x4D9C: the caller's registers back. */
SPU_FC void spu_fs_leave(const uint8_t* ls, u128* gpr, u128 sp)
{
    gpr[0] = spu_rc_ls_read(ls, sp._u32[0] + 0x170u); sp = spu_ai(sp, 352); gpr[1] = sp;
    for (uint32_t k = 0; k < 15u; k++) gpr[80u + k] = spu_rc_ls_read(ls, sp._u32[0] - 16u - 16u * k);
}
#endif
#endif
