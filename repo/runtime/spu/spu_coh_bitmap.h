/*
 * ps3recomp - the SPU reserved-line bitmap, for inline store paths
 *
 * Every guest store asks whether an SPU has reserved its 128-byte line
 * (spu_coherency.h). The PPU store paths test the bitmap here, inline, rather
 * than through a call into spu_coherency.c.
 *
 * g_spu_coh_bits is NULL until an SPU reserves its first line, so a title that
 * runs no SPU code pays one load and branch per store. It is one merged
 * definition per program (selectany / weak): a target that links the store
 * paths without spu_coherency.c, such as the PPU loader fixtures, sees NULL
 * and never a reserved line.
 */

#ifndef SPU_COH_BITMAP_H
#define SPU_COH_BITMAP_H

#include <stdint.h>

#if defined(_MSC_VER)
#  define SPU_COH_SHARED __declspec(selectany)
#else
#  define SPU_COH_SHARED __attribute__((weak))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SPU_COH_LINE_SHIFT  7   /* 128-byte lines */

/* One bit per line over the 32-bit guest address space; spu_coherency.c
 * publishes it on the first reservation and only ever sets bits. */
SPU_COH_SHARED const unsigned char* g_spu_coh_bits = 0;

/* MotorStorm port: the same bitmap for lines some PPU thread has ever tried a
 * stwcx./stdcx. on (ppu_loader.cpp). Any other line has no PPU reservation to
 * break, so a write to it need not look through every PPU context. */
SPU_COH_SHARED const unsigned char* g_ppu_cas_bits = 0;

static inline int ppu_cas_line_seen(uint32_t addr)
{
    const unsigned char* bits = __atomic_load_n(&g_ppu_cas_bits, __ATOMIC_RELAXED);
    if (!bits) return 0;
    const uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (__atomic_load_n(&bits[line >> 3], __ATOMIC_RELAXED) >> (line & 7)) & 1;
}

static inline int spu_coh_line_reserved(uint32_t addr)
{
    const unsigned char* bits = g_spu_coh_bits;
    if (!bits) return 0;
    const uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (bits[line >> 3] >> (line & 7)) & 1;
}

/* Does any 128-byte line intersect the non-wrapping inclusive range?
 * A negative test is only a hint for the caller's initial copy path:
 * it must still recheck after an unlocked write. Read the same
 * monotonically marked bytes as spu_coh_line_reserved, but once per
 * eight lines; no unaligned wider load and no read past the endpoints. */
static inline int spu_coh_span_marked(uint32_t first, uint32_t last)
{
    const unsigned char* bits = g_spu_coh_bits;
    if (!bits || first > last) return 0;
    const uint32_t a = first >> SPU_COH_LINE_SHIFT;
    const uint32_t b = last >> SPU_COH_LINE_SHIFT;
    const uint32_t first_byte = a >> 3, last_byte = b >> 3;
    const unsigned start_mask = 0xffu << (a & 7u);
    const unsigned end_mask = 0xffu >> (7u - (b & 7u));
    if (first_byte == last_byte)
        return (bits[first_byte] & start_mask & end_mask) != 0;
    if (bits[first_byte] & start_mask) return 1;
    for (uint32_t i = first_byte + 1; i < last_byte; ++i)
        if (bits[i]) return 1;
    return (bits[last_byte] & end_mask) != 0;
}

#ifdef __cplusplus
}
#endif

#endif /* SPU_COH_BITMAP_H */
