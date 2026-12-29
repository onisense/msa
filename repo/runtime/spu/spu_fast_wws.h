/* The job manager of Sony's WWS library (pm_wwsjob), as MotorStorm Apocalypse uses it: some 580 jobs, 1300 interrupts and 17000 looks at the entries
 * of its command lists a frame with 16 cars. Its lists, tables and decisions stay the lifted code's; here are the pieces that were asked most often.
 * After spu_fast_cull.h, for SPU_FC. */
#ifndef SPU_FAST_WWS_H
#define SPU_FAST_WWS_H
#if defined(__AVX2__) && !defined(SPU_RC_TEST)
extern int g_ps3_jr;                                        /* PS3_JOBREC, spu_jobrec.c */
SPU_FC uint32_t spu_fw_w(const uint8_t* ls, uint32_t a) { uint32_t w; memcpy(&w, ls + (a & 0x3FFFCu), 4); return __builtin_bswap32(w); }
SPU_FC uint64_t spu_fw_d(const uint8_t* ls, uint32_t a) { uint64_t w; memcpy(&w, ls + a, 8); return __builtin_bswap64(w); }
/* LS 0x28E0: 256 bits, those of [at, at + n) set: the kilobytes of the local store that a buffer takes. */
SPU_FC int spu_fw_mask(uint32_t at, uint32_t n, u128* r3, u128* r4)
{
    const uint32_t end = at + n;
    if (at > 255u || end - 1u > 255u || n > 256u) return 0;
    const unsigned __int128 all = ~(unsigned __int128)0;
    const unsigned __int128 a = at < 128u ? (all >> at) & (end < 128u ? all << (128u - end) : all) : 0;
    const unsigned __int128 b = end > 128u ? (at > 128u ? all >> (at - 128u) : all) & (all << (256u - end)) : 0;
    for (int k = 0; k < 4; k++) { r3->_u32[k] = (uint32_t)(a >> (96 - 32 * k)); r4->_u32[k] = (uint32_t)(b >> (96 - 32 * k)); }
    return 1;
}
/* Is one of the bits [at, at + n) set in the 32 bytes at ls + a? */
SPU_FC int spu_fw_any(const uint8_t* ls, uint32_t a, uint32_t at, uint32_t end)
{
    for (uint32_t k = at >> 6; k <= (end - 1u) >> 6; k++) {
        uint64_t m = spu_fw_d(ls, a + 8u * k);
        if (at > 64u * k) m &= ~0ull >> (at - 64u * k);
        if (end < 64u * k + 64u) m &= ~0ull << (64u * k + 64u - end);
        if (m) return 1;
    }
    return 0;
}
/* LS 0x1C68, an entry that wants a buffer: certain that there is none for it now? Five looks in six end so. It goes through the slots of its kind the
 * way LS 0x1CD0 (is it there already?) and LS 0x1DA8 (the best one that may be given away) do, and changes nothing; whatever may
 * succeed is left to them. w0, w1: the entry; list: 8 bytes a slot, the first bit says that it may be used; n of them, of len kilobytes, the first at base. */
static __attribute__((noinline, unused)) int spu_fw_none(const uint8_t* ls, uint32_t w0, uint32_t w1, uint32_t set, uint32_t r11, uint32_t n, uint32_t list,
                                                  uint32_t len, uint32_t base, uint32_t strict)
{
    if (w0 & 0x10000u) return 0;
    if (!set) return 1;
    if ((int32_t)n <= 0) return 1;
    if (n > 64u || (list & 7u) || list > 0x3F000u || (len & ~0x1FFu) || !len || base > 255u) return 0;
    const uint32_t rec = spu_fw_w(ls, ((w0 >> 3) & 60u) + (r11 << 6) + 0xDF0u);
    if ((w0 & 0x8000u) && (set >> 16) == (rec >> 16)) {
        const uint8_t* own = ls + 0xEB0u + 8u * (rec & 255u); const uint32_t need = w0 >> 18;
        for (uint32_t k = 0; k < n; k++) {
            const uint32_t b0 = spu_fw_w(own + 8u * k, 0), b1 = spu_fw_w(own + 8u * k, 4);
            if ((b0 & 0x40000000u) && (ls[list + 8u * k] & 0x80u) && (b1 ^ w1) <= 15u && need <= ((b0 >> 8) & 0x3FFFu)) return 0;
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        if (!(ls[list + 8u * k] & 0x80u)) continue;
        const uint32_t at = k * len + base, end = at + len;
        if (end > 256u) return 0;
        if (spu_fw_any(ls, 0x1230u, at, end) || (strict && spu_fw_any(ls, 0x1250u, at, end))) continue;
        return 0;
    }
    return 1;
}
/* LS 0x3FEC0: the interrupt handler writes itself a stub that puts registers 0 to 75 on the stack's top, or takes them back, and calls it: twice an
 * interrupt. The handler has just made it, so its first words say all there is to know. */
SPU_FC int spu_fw_stub(spu_context* ctx)
{
    uint8_t* const ls = ctx->ls; u128* const r = ctx->gpr;
    const uint64_t first = spu_fw_d(ls, 0x3FEC0u), last = spu_fw_d(ls, 0x3FFE8u);
    const __m256i swap = _mm256_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12, 3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12);
    if (g_ps3_jr > 0 || spu_fw_w(ls, 0x3FFF0u) != 0x35002780u) return 0;                  /* bi $79 */
    if (first == 0x20FF380020FF3A01ull && last == 0x20FFCC4A20FFCE4Bull) {               /* stqa */
        for (int k = 0; k < 76; k += 2)
            _mm256_storeu_si256((__m256i*)(ls + 0x3F9C0 + 16 * k), _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)&r[k]), swap));
        return 1;
    }
    if (first == 0x30FF380030FF3A01ull && last == 0x30FFCC4A30FFCE4Bull) {               /* lqa */
        for (int k = 0; k < 76; k += 2)
            _mm256_storeu_si256((__m256i*)&r[k], _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(ls + 0x3F9C0 + 16 * k)), swap));
        return 1;
    }
    return 0;
}
#else
#define spu_fw_mask(...) 0
#define spu_fw_none(...) 0
#define spu_fw_stub(ctx) 0
#endif
#endif
