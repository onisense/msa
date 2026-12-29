/* MotorStorm Apocalypse's hierarchy job (hierarchyevaluate): the place of every part of a car, a rider or a bridge in the world, a matrix each.
 * After spu_fast_cull.h, for SPU_FC. Compared with the lifted code on recorded jobs (PS3_JOBREC, PS3_JOBREPLAY). */
#ifndef SPU_FAST_HIER_H
#define SPU_FAST_HIER_H
#if defined(SPU_FLOAT_RZ_STATIC) && defined(__AVX2__) && defined(__FMA__) && !defined(SPU_RC_TEST)
/* The job reads main memory through a cache of its own: 32 sets of four lines of 128 bytes, and at 0x4000 a quadword of tags for each set: the address over
 * its set, an age, and in the lowest bit whether the line goes back to memory. Every look makes the lines of the set two older and gives the one it finds
 * the byte `used`. The lifted code writes that byte by itself and the next look, mostly at the same set, reads the whole quadword: the CPU waits for the
 * store each time. A line that is not there took a dozen functions, each with interrupts off or on again; here it is one, with the same commands. */
#define SPU_FH_NONE 0
#define SPU_FH_TAGS 0x4000u
SPU_FC __m128i spu_fh_host(void) { return _mm_set_epi8(12,13,14,15, 8,9,10,11, 4,5,6,7, 0,1,2,3); }
SPU_FC __m128i* spu_fh_set(uint8_t* ls, uint32_t base, uint32_t set) { return (__m128i*)(ls + ((base + SPU_FH_TAGS + 16u * set) & (SPU_LS_MASK & ~15u))); }
SPU_FC uint32_t spu_fh_gb(__m128i m)                                         /* gather bits: the first word's is the highest */
{
    static const uint8_t back[16] = { 0,8,4,12, 2,10,6,14, 1,9,5,13, 3,11,7,15 };
    return back[_mm_movemask_ps(_mm_castsi128_ps(m))];
}
SPU_FC void spu_fh_dma(spu_context* ctx, uint32_t lsa, uint32_t ea, uint32_t tag, uint32_t cmd)
{
    ctx->mfc_lsa = lsa; ctx->mfc_eal = ea; ctx->mfc_size = 0x80u; ctx->mfc_tag = tag & 0x1Fu; spu_mfc_cmd(ctx, cmd);
}
SPU_FC void spu_fh_wait(spu_context* ctx, uint32_t tag) { ctx->mfc_tag_mask = spu_rc_shl(1, tag); spu_mfc_tag_update(ctx, 1); (void)spu_rdch(ctx, MFC_RdTagStat); }
/* LS 0x5C20 (the same code is in renderablejob, pvsjob and one more): a line into the oldest place of its set, what was there back to memory if it must; its address. */
static __attribute__((noinline)) uint32_t spu_fh_fetch(spu_context* ctx, uint8_t* ls, uint32_t base, uint32_t line, uint32_t tag, uint32_t set, uint32_t used, uint32_t table)
{
    __m128i* const p = spu_fh_set(ls, base, set);
    const __m128i t = _mm_shuffle_epi8(_mm_loadu_si128(p), spu_fh_host()), old = _mm_and_si128(t, _mm_set1_epi32(254));
    __m128i any = _mm_or_si128(old, _mm_shuffle_epi32(old, 0x4E)); any = _mm_or_si128(any, _mm_shuffle_epi32(any, 0xB1));
    const uint32_t way = ls[table + spu_fh_gb(_mm_cmpgt_epi32(old, _mm_srli_epi32(any, 1)))], at = base + (((set << 2) + way) << 7);
    const uint32_t was = spu_rc_word((const uint8_t*)p, 0, way << 2);
    if (was & 1u) {
        const uint32_t out = spu_rc_word(ls, base + 0x4204u, base + 0x4204u);
        spu_fh_dma(ctx, at, ((was >> 8) << 12) + (set << 7), out, 0x20u);
        spu_fh_wait(ctx, spu_rc_word(ls, base + 0x4204u, base + 0x4204u));
    }
    spu_fh_dma(ctx, at, line, spu_rc_word(ls, base + 0x4200u, base + 0x4200u), 0x40u);
    spu_fh_wait(ctx, spu_rc_word(ls, base + 0x4200u, base + 0x4200u));
    ctx->int_enable = 1;
    spu_rc_put4((uint8_t*)p, 0, way << 2, tag << 8 | (used & 0xFFu));
    return at;
}
/* LS 0x5DD0: all lines that must go back, and the wait for them. The lifted function is three plain instructions before its loop, so it is known by name. */
SPU_FC int spu_fh_is_flush(const char* f)
{
    return !SPU_FH_NONE && (!strcmp(f, "jobmod_7fd9a3bba91d_e18F8_spu_func_00005DD0") || !strcmp(f, "jobmod_176fe5a90d56_e4F08_spu_func_00015530") ||
           !strcmp(f, "jobmod_2ca0393d77ad_e3778_spu_func_00015870") || !strcmp(f, "jobmod_3a4efdc828fc_e3E50_spu_func_00008328") ||
           !strcmp(f, "jobmod_eada60201e82_e3880_spu_func_00008F38"));
}
static __attribute__((noinline)) void spu_fh_flush(spu_context* ctx, uint8_t* ls, uint32_t base)
{
    for (uint32_t set = 0; set < 32; set++) {
        const __m128i* const p = spu_fh_set(ls, base, set);
        int m = _mm_movemask_ps(_mm_castsi128_ps(_mm_slli_epi32(_mm_shuffle_epi8(_mm_loadu_si128(p), spu_fh_host()), 31)));
        for (; m; m &= m - 1) {
            const uint32_t way = (uint32_t)__builtin_ctz((unsigned)m), was = spu_rc_word((const uint8_t*)p, 0, way << 2);
            spu_fh_dma(ctx, base + (((set << 2) + way) << 7), ((was >> 8) << 12) + (set << 7), spu_rc_word(ls, base + 0x4204u, base + 0x4204u), 0x20u);
        }
    }
    spu_fh_wait(ctx, spu_rc_word(ls, base + 0x4204u, base + 0x4204u));
    ctx->int_enable = 1;
}
typedef struct { spu_context* ctx; uint8_t* ls; uint32_t base, some; __m128i way, used; } spu_fh_cache;
SPU_FC uint32_t spu_fh_look(const spu_fh_cache* c, uint32_t ea)               /* the address in local store */
{
    static const uint32_t at[4][4] __attribute__((aligned(16))) = { { 0xFF000000u, 0, 0, 0 }, { 0, 0xFF000000u, 0, 0 }, { 0, 0, 0xFF000000u, 0 }, { 0, 0, 0, 0xFF000000u } };
    const uint32_t set = ea >> 7 & 31u, tag = ea >> 12 & c->some;
    __m128i* const p = spu_fh_set(c->ls, c->base, set);
    const __m128i t = _mm_add_epi8(_mm_loadu_si128(p), _mm_set1_epi32(0x02000000));
    const __m128i same = _mm_cmpeq_epi32(_mm_and_si128(t, _mm_set1_epi32(0x00FFFFFF)), _mm_set1_epi32((int)__builtin_bswap32(tag << 8)));
    const uint32_t way = ((const uint8_t*)&c->way)[spu_fh_gb(same)] - 1u;
    if (__builtin_expect(way > 3u, 0)) { _mm_storeu_si128(p, t); return spu_fh_fetch(c->ctx, c->ls, c->base, ea & ~127u, tag, set, 1, 0x5F20u) + (ea & 127u); }
    _mm_storeu_si128(p, _mm_blendv_epi8(t, c->used, _mm_load_si128((const __m128i*)at[way])));
    return c->base + (((set << 2) + way) << 7) + (ea & 127u);
}
SPU_FC __m256i spu_fh_two(const uint8_t* ls, uint32_t a)                      /* two quadwords, words in host order */
{
    const __m256i swap = _mm256_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12, 3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12);
    return _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(ls + a)), swap);
}
/* Numbers that only the SPU has, or near them: a row at a time, with its own sums. */
static __attribute__((noinline)) void spu_fh_odd(uint8_t* ls, uint32_t own, uint32_t to, const u128 p[4])
{
    u128 r[4];
    for (uint32_t i = 0; i < 4; i++) {
        const u128 l = spu_rc_ls_read(ls, own + 16 * i); u128 e[4];
        for (int k = 0; k < 4; k++) for (int j = 0; j < 4; j++) e[k]._u32[j] = l._u32[k];
        r[i] = spu_fa(spu_fma(p[2], e[2], spu_fm(p[0], e[0])), spu_fma(p[3], e[3], spu_fm(p[1], e[1])));
    }
    for (uint32_t i = 0; i < 4; i++) spu_rc_ls_write(ls, to + 16 * i, r[i]);
}
/* LS 0x4FD8: parts from the i-th on, whose own matrices are in one of two buffers of eight. Keeps the matrix a part had, then makes the new one from its own
 * and its parent's; one that is its own parent takes its own, and the move in it goes to a list. Stops before a new eight (that waits for a DMA) and before
 * the last part. How many parts it did. */
SPU_FC uint32_t spu_fh_walk(spu_context* ctx, uint8_t* ls, uint32_t sp, uint32_t job, uint32_t head, uint32_t i, uint32_t parents, uint32_t to, uint32_t old,
                            uint32_t tags, uint32_t some, uint32_t low, uint32_t all, uint32_t used, uint32_t moves, u128 last, u128 way, u128 k99, u128 kx, u128 ky, u128 kz, u128 kw)
{
    if (!(i & 7u) || ctx->irq_saved) return 0;
    const __m128i first = _mm_set1_epi32(0x00010203), one = _mm_set1_epi32(0x04040404);
    __m128i odd = _mm_xor_si128(_mm_loadu_si128((const __m128i*)&k99), first), w = first;
    odd = _mm_or_si128(odd, _mm_xor_si128(_mm_loadu_si128((const __m128i*)&kx), w)); w = _mm_add_epi32(w, one);
    odd = _mm_or_si128(odd, _mm_xor_si128(_mm_loadu_si128((const __m128i*)&ky), w)); w = _mm_add_epi32(w, one);
    odd = _mm_or_si128(odd, _mm_xor_si128(_mm_loadu_si128((const __m128i*)&kz), w)); w = _mm_add_epi32(w, one);
    odd = _mm_or_si128(odd, _mm_xor_si128(_mm_loadu_si128((const __m128i*)&kw), w));
    if (!_mm_testz_si128(odd, odd) || low != 0xFFFFu || tags != SPU_FH_TAGS || ((to | old | all) & 63u) || (sp & 15u)) return 0;
    const spu_fh_cache c = { ctx, ls, spu_rc_ls_word(ls, 0xA250), some, _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)&way), spu_fh_host()), _mm_set1_epi32((int)(used << 24)) };
    if ((c.base & 127u) || c.base > SPU_LS_SIZE - 0x4400u) return 0;
    const uint32_t own = head + ((spu_rc_word(ls, head + 1100u, head + 1100u + 13u) & 0xFFu) << 9);
    if ((own & 15u) || own > SPU_LS_SIZE - 512u) return 0;
    uint32_t n = 0;
    for (; i & 7u; i++, n++, to += 64, old += 64, parents += 4, moves += 16) {
        if ((spu_rc_word(ls, job + 0x10u, 10) & 0xFFFFu) <= i + 1u) break;
        const uint32_t mine = own + (i & 7u) * 64u, at = spu_fh_look(&c, to);
        const __m256i s01 = _mm256_loadu_si256((const __m256i*)(ls + at)), s23 = _mm256_loadu_si256((const __m256i*)(ls + at + 32));
        const uint32_t was = spu_fh_look(&c, old);
        _mm256_storeu_si256((__m256i*)(ls + was), s01); _mm256_storeu_si256((__m256i*)(ls + was + 32), s23);
        const uint32_t pa = parents + spu_rc_word(ls, job + 0x10u, 4), parent = spu_rc_word(ls, pa, pa);
        if (parent == i) {
            const u128 a = spu_rc_ls_read(ls, mine), b = spu_rc_ls_read(ls, mine + 16), d = spu_rc_ls_read(ls, mine + 32); u128 e = spu_rc_ls_read(ls, mine + 48); e._u32[3] = 0;
            const uint32_t o = spu_fh_look(&c, to);
            spu_rc_ls_write(ls, sp + 0x50, last); spu_rc_ls_write(ls, sp + 0x20, a); spu_rc_ls_write(ls, sp + 0x30, b); spu_rc_ls_write(ls, sp + 0x40, d);
            spu_rc_ls_write(ls, moves, e);
            spu_rc_ls_write(ls, o, a); spu_rc_ls_write(ls, o + 16, b); spu_rc_ls_write(ls, o + 32, d); spu_rc_ls_write(ls, o + 48, last);
            continue;
        }
        const uint32_t from = spu_fh_look(&c, all + (parent << 6));
        const __m256i p01 = spu_fh_two(ls, from), p23 = spu_fh_two(ls, from + 32), l01 = spu_fh_two(ls, mine), l23 = spu_fh_two(ls, mine + 32);
        const uint32_t o = spu_fh_look(&c, to);
        const __m256i most = _mm256_max_epu32(_mm256_max_epu32(_mm256_slli_epi32(p01, 1), _mm256_slli_epi32(p23, 1)),
                                              _mm256_max_epu32(_mm256_slli_epi32(l01, 1), _mm256_slli_epi32(l23, 1)));
        const __m256i big = _mm256_set1_epi32((int)(2u * SPU_FC_BIG));
        if (__builtin_expect(!_mm256_testc_si256(_mm256_cmpeq_epi32(_mm256_max_epu32(most, big), big), _mm256_set1_epi32(-1)), 0)) {
            u128 p[4]; _mm256_storeu_si256((__m256i*)&p[0], p01); _mm256_storeu_si256((__m256i*)&p[2], p23);
            spu_fh_odd(ls, mine, o, p);
            continue;
        }
        const __m256 p0 = _mm256_castsi256_ps(_mm256_permute2x128_si256(p01, p01, 0x00)), p1 = _mm256_castsi256_ps(_mm256_permute2x128_si256(p01, p01, 0x11));
        const __m256 p2 = _mm256_castsi256_ps(_mm256_permute2x128_si256(p23, p23, 0x00)), p3 = _mm256_castsi256_ps(_mm256_permute2x128_si256(p23, p23, 0x11));
        const __m256i swap = _mm256_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12, 3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12);
#define SPU_FH_ROWS(l, k) do { const __m256 q = _mm256_castsi256_ps(l);                                                                         \
            const __m256 u = _mm256_fmadd_ps(p2, _mm256_permute_ps(q, 0xAA), _mm256_mul_ps(p0, _mm256_permute_ps(q, 0x00)));                       \
            const __m256 v = _mm256_fmadd_ps(p3, _mm256_permute_ps(q, 0xFF), _mm256_mul_ps(p1, _mm256_permute_ps(q, 0x55)));                       \
            const __m256 s = _mm256_add_ps(u, v);                                                                                                  \
            const __m256 z = _mm256_and_ps(s, _mm256_cmp_ps(s, _mm256_setzero_ps(), _CMP_NEQ_OQ));                    /* no -0 on the SPU */    \
            _mm256_storeu_si256((__m256i*)(ls + o + (k)), _mm256_shuffle_epi8(_mm256_castps_si256(z), swap)); } while (0)
        SPU_FH_ROWS(l01, 0); SPU_FH_ROWS(l23, 32);
#undef SPU_FH_ROWS
    }
    return n;
}
#else
#define spu_fh_walk(...) 0u
#define spu_fh_fetch(...) 0u
#define spu_fh_flush(...) (void)0
#define spu_fh_is_flush(f) 0
#define SPU_FH_NONE 1
#endif
#endif
