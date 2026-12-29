/* PS3_TIMELINE=<go file>:<records>:<out file> -- who runs what, and when.
 *
 * Once <go file> exists, every change of the program an SPU executes, every wait of an SPU and
 * every usleep() of a guest PPU thread is stamped until <records> are taken; then <out file> gets
 * one line each: nanoseconds, lane, kind, value, caller (for an SPU its pc, and the host cpu above bit 24). tools/dev/timeline.py reads it.
 * PS3_TIMELINE_LATE=<us>[,<files>]: go round and round instead, and when a frame has taken longer than that after two that have
 * not, write what the records hold two frames later to <out file>.<n>, and go on (4 files at most, unless told otherwise).
 * PS3_TIMELINE_LATE=<us>,<files>,<mean us>: also when 20 frames in a row took more than that on average.
 * Off (the default) it costs one load per slow-path SPU branch. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if !defined(_WIN32) || defined(PS3_MINGW)
#include <unistd.h>
#include <pthread.h>

typedef struct { uint64_t ns; uint32_t lane, kind, val, lr, flip; } tl_rec;
static tl_rec* s_rec; static uint32_t s_cap, s_n; static char s_go[512], s_out[512];
volatile int g_ps3_tl = -1;           /* -1 not looked at yet, 0 off, 1 waiting for the go file, 2 taking */

extern uint32_t cellGcm_flip_request_count(void) __attribute__((weak));   /* the SPU tests have no graphics */

static uint32_t s_late_us, s_slow_us, s_run_us, s_run_n, s_files = 4, s_written, s_flip, s_stop_at; static uint64_t s_flip_ns; static uint32_t s_took[2];
static uint64_t tl_now(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* Called from the guest's usleep, often enough to notice the file and too rarely to matter. */
void ps3_tl_poll(void)
{
    if (g_ps3_tl == 0 || g_ps3_tl >= 2) return;
    if (g_ps3_tl < 0) {
        static int once; if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) return;
        const char* e = getenv("PS3_TIMELINE"); unsigned n = 0;
        if (e && sscanf(e, "%511[^:]:%u:%511s", s_go, &n, s_out) == 3 && n && n <= 20000000u) {
            s_cap = n; s_rec = (tl_rec*)calloc(n, sizeof *s_rec);
            const char* l = getenv("PS3_TIMELINE_LATE"); if (l) sscanf(l, "%u,%u,%u", &s_late_us, &s_files, &s_slow_us);
        }
        g_ps3_tl = s_rec ? 1 : 0;
        return;
    }
    static uint64_t last; const uint64_t t = tl_now();
    if (t - last < 20000000ull) return;
    last = t;
    if (access(s_go, F_OK) == 0) g_ps3_tl = 2;
}

static void* tl_write_late(void* unused)
{
    (void)unused;
    usleep(2000);                           /* the others finish their last record */
    char name[540]; snprintf(name, sizeof name, "%s.%u", s_out, s_written);
    FILE* f = fopen(name, "w");
    const uint32_t end = s_n, from = end > s_cap ? end - s_cap : 0u;
    if (f) {
        for (uint32_t i = from; i != end; i++) {
            const tl_rec* r = &s_rec[i % s_cap];
            fprintf(f, "%llu %x %c %x %x %u\n", (unsigned long long)r->ns, r->lane, (char)r->kind, r->val, r->lr, r->flip);
        }
        fclose(f);
    }
    fprintf(stderr, "[timeline] a late frame, flip %u: %u records in %s\n", s_stop_at - 2u, end - from, name);
    s_n = 0; s_stop_at = 0; s_flip_ns = 0; s_took[0] = s_took[1] = ~0u;
    g_ps3_tl = ++s_written < s_files ? 2 : 0;
    return NULL;
}
static void tl_mark_round(uint32_t lane, uint32_t kind, uint32_t val, uint32_t lr)
{
    const uint64_t now = tl_now(); const uint32_t flip = cellGcm_flip_request_count ? cellGcm_flip_request_count() : 0;
    tl_rec* r = &s_rec[__atomic_fetch_add(&s_n, 1u, __ATOMIC_RELAXED) % s_cap];
    r->lane = lane; r->kind = kind; r->val = val; r->lr = lane < 0x10000u ? lr | (uint32_t)sched_getcpu() << 24 : lr; r->flip = flip; r->ns = now;
    uint32_t was = __atomic_load_n(&s_flip, __ATOMIC_RELAXED);
    if (flip == was || !__atomic_compare_exchange_n(&s_flip, &was, flip, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    const uint32_t took = s_flip_ns ? (uint32_t)((now - s_flip_ns) / 1000u) : 0u;      /* one thread a frame gets here */
    s_flip_ns = now;
    if (s_stop_at && flip >= s_stop_at) {
        if (__sync_bool_compare_and_swap(&g_ps3_tl, 2, 3)) { pthread_t t; if (!pthread_create(&t, NULL, tl_write_late, NULL)) pthread_detach(t); }
    }
    else if (!s_stop_at && took > s_late_us && s_took[0] < 18500u && s_took[1] < 18500u) s_stop_at = flip + 2u;
    if (s_slow_us && !s_stop_at) {
        s_run_us += took;
        if (++s_run_n >= 20u) { if (s_run_us / 20u > s_slow_us && s_run_us / 20u < 40000u) s_stop_at = flip + 2u; s_run_us = s_run_n = 0; }
    }
    s_took[1] = s_took[0]; s_took[0] = took ? took : ~0u;
}

void ps3_tl_mark(uint32_t lane, uint32_t kind, uint32_t val, uint32_t lr)
{
    if (s_late_us) { tl_mark_round(lane, kind, val, lr); return; }
    const uint32_t i = __atomic_fetch_add(&s_n, 1u, __ATOMIC_RELAXED);
    if (i < s_cap) { tl_rec* r = &s_rec[i]; r->lane = lane; r->kind = kind; r->val = val; r->lr = lane < 0x10000u ? lr | (uint32_t)sched_getcpu() << 24 : lr; r->flip = cellGcm_flip_request_count ? cellGcm_flip_request_count() : 0; r->ns = tl_now(); }
    if (i != s_cap + 64u) return;     /* a little later: the others have finished their last record */
    g_ps3_tl = 0;
    FILE* f = fopen(s_out, "w"); if (!f) return;
    for (uint32_t k = 0; k < s_cap; k++)
        fprintf(f, "%llu %x %c %x %x %u\n", (unsigned long long)s_rec[k].ns, s_rec[k].lane, (char)s_rec[k].kind, s_rec[k].val, s_rec[k].lr, s_rec[k].flip);
    fclose(f); fprintf(stderr, "[timeline] %u records in %s\n", s_cap, s_out);
}
#else
volatile int g_ps3_tl = 0;
void ps3_tl_poll(void) {}
void ps3_tl_mark(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { (void)a; (void)b; (void)c; (void)d; }
#endif
