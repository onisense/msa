/* How the first thread of a title waits for work it has given to the SPUs.
 *
 * A game's main thread waits for its jobs many times a frame. It either looks at a flag and sleeps 100-250 us in between, or sleeps on
 * an event queue. Each such wait ends late: by half the sleep on average in the first case, by the time the kernel takes to bring
 * the thread back in the second. The CPU can doze instead for a few microseconds at a time (TPAUSE: the core stays with the thread, in a
 * state that takes little power) and look again.
 *
 * On a CPU whose cores share a power limit it does not pay: MotorStorm Apocalypse on an i7-12650H, frames of 22 ms, 1: +0.3 ms, 2: +0.6 ms
 * (what the waiting thread burns, the others lack). So it is off. PPU_DOZE=0: as the title asked; 1: sleeps of 50 us; 2: doze.
 *PPU_DOZE_TURNS=<s>: that and 0 in turns, to compare. */
#ifndef PS3_PPU_DOZE_H
#define PS3_PPU_DOZE_H
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#ifdef __linux__
#include <sys/prctl.h>
#elif !defined(prctl)
#define PR_SET_TIMERSLACK 0
#define prctl(...) ((void)0)
#endif
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
#include <immintrin.h>
#include <cpuid.h>
static inline int ppu_doze_can(void)
{
    static int can = -1;
    if (can < 0) { unsigned a, b, c = 0, d; can = __get_cpuid_count(7, 0, &a, &b, &c, &d) && (c >> 5 & 1); }
    return can;
}
/* Up to about ns nanoseconds (2.7 ticks each; the exact length does not matter). */
__attribute__((target("waitpkg"))) static inline void ppu_doze(unsigned ns) { _tpause(0, __rdtsc() + (uint64_t)ns * 27 / 10); }
#else
static inline int ppu_doze_can(void) { return 0; }
static inline void ppu_doze(unsigned ns) { (void)ns; }
#endif
static inline int ppu_doze_mode(void)
{
    static int mode = -1, turns;
    if (mode < 0) {
        const char* t = getenv("PPU_DOZE_TURNS"); turns = t ? atoi(t) : 0;
        const char* e = getenv("PPU_DOZE"); int m = e && *e ? atoi(e) : 0;
        if (m == 2 && !ppu_doze_can()) m = 1;
        mode = m;
    }
    if (turns) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); if (t.tv_sec / turns & 1) return 0; }
    return mode;
}
#endif
