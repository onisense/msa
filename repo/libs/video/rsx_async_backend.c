/* See rsx_async_backend.h. MotorStorm port. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "rsx_async_backend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if (defined(__linux__) || defined(PS3_MINGW))
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <immintrin.h>
#define CPU_RELAX() _mm_pause()
#else
#define CPU_RELAX() sched_yield()
#endif

#define LOAD(p)      __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define STORE(p, v)  __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define ALIGN64      __attribute__((aligned(64)))

#define RING_BYTES   (128u << 20)           /* power of two */
#define RING_MAX_REC (16u << 20)            /* larger payloads go by pointer */
#define N_JOBS       16384u                 /* power of two */
#define MAX_WORKERS  8
#define N_HANDLES    16384u
#define N_VIEW_HASH  4096u
/* Threads are woken for a batch, not for each command. A laptop's clock follows
 * its power budget, so time spent spinning or in futex calls slows every other
 * thread; the backend picks up jobs nobody took, and everything that waits for
 * the queue flushes it first. */
#define WAKE_JOBS    12u
#define WAKE_BYTES   (48u << 10)
#define SPIN_NS      2000
#define VS_CAP       ((RSX_DSP_NUM_CONSTANTS + 2) * 16u)

/* ---- sleeping and waking ------------------------------------------------- */
/* Every waiter spins briefly, then sleeps on `seq`. A waker bumps seq and
 * makes the syscall only when someone sleeps. */
typedef struct { ALIGN64 u32 seq; u32 sleepers; } gate;

static void gate_wake(gate* g, int n)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&g->sleepers, __ATOMIC_RELAXED)) return;
    __atomic_fetch_add(&g->seq, 1, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, &g->seq, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0);
}
static u64 now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}
/* Wait until `cond` holds. The 2 ms timeout only bounds the damage of a bug. */
#define GATE_WAIT(g, spin_ns, cond) do {                                          \
    if (cond) break;                                                              \
    const u64 t_end_ = now_ns() + (spin_ns);                                      \
    int done_ = 0;                                                                \
    do { for (int k_ = 0; k_ < 32 && !done_; k_++) { CPU_RELAX(); done_ = (cond); } \
    } while (!done_ && now_ns() < t_end_);                                        \
    while (!done_) {                                                              \
        const u32 s_ = __atomic_load_n(&(g)->seq, __ATOMIC_SEQ_CST);              \
        __atomic_fetch_add(&(g)->sleepers, 1, __ATOMIC_SEQ_CST);                  \
        if (!(cond)) {                                                            \
            const struct timespec to_ = { 0, 2000000 };                           \
            syscall(SYS_futex, &(g)->seq, FUTEX_WAIT_PRIVATE, s_, &to_, NULL, 0); \
        }                                                                         \
        __atomic_fetch_sub(&(g)->sleepers, 1, __ATOMIC_SEQ_CST);                  \
        done_ = (cond);                                                           \
    }                                                                             \
} while (0)

/* ---- state --------------------------------------------------------------- */

enum { OP_PAD, OP_CALL, OP_DRAW, OP_VSCONST, OP_PSCONST, OP_CLEAR_COLOR, OP_CLEAR_DEPTH,
       OP_TEX_CREATE, OP_TEX_UPLOAD, OP_TEX_CREATE_3D, OP_TEX_UPLOAD_3D, OP_TARGET_WRITE, OP_RELEASE, OP_VIEW, OP_DEPTH_SNAP,
       OP_COLOR_SNAP, OP_COLOR_SUBRECT, OP_DEPTH_AS_COLOR, OP_RG16F, OP_BLIT, OP_PRESENT,
       OP_READBACK, OP_TALLY, OP_COUNT };

typedef struct { u32 op, size; } rec_hdr;      /* size includes the header, 16-aligned */

typedef struct {
    u32 virt, prev, surf, fmt, w, h, mips, faces, remap, rsx_fmt;
} rec_make;
typedef struct {
    u32 tex, face, mip, x, y, w, h, row_bytes, rows;
    void* heap;                               /* the rows, when not inline */
} rec_upload;
typedef struct {
    u32 pipeline, n_targets, targets[RSX_BE_MAX_COLOR_TARGETS], depth;
    u32 tex_mask, vtex_mask, stencil_ref, bias_bits, have;
    float vp[4]; u32 sc[4];
    float bounds[2], bias[2];
    u32 topology;
    struct rsx_geom_job* job;                 /* NULL: arrays by pointer below */
    u32 job_seq, vertex_count, stride, index_count;
    void *verts, *indices;
    u32 kept[3];                              /* the backend's: where the arrays are for the next pass */
    /* then popcount(tex_mask) x { u32 virt; rsx_be_sampler_desc } */
} rec_draw;
typedef struct { u32 virt; rsx_be_sampler_desc samp; } rec_tex;
typedef struct { u32 lo, hi, bytes; } rec_const;
typedef struct { u32 obj, flags, stencil, rect; float v[4]; u32 r[4]; } rec_clear;
typedef struct { u32 src, s[4], dst, d[4]; int linear; } rec_blit;
typedef struct {
    u32 surf, x, y, w, h, bpp; void (*done)(const void*, u8*); u8 ctx[128];
} rec_readback;
typedef struct { void (*fn)(void*); void* arg; } rec_call;

typedef struct { u32 surf, remap, fmt, virt, next; } view_ent;

static struct {
    const rsx_draw_backend* real;
    int on, started;

    u8* ring;
    ALIGN64 u64 head;                          /* written by the walker */
    u64 head_local, tail_seen, woken_at;
    ALIGN64 u64 tail;                          /* written by the backend thread */
    gate work, space, sync;
    ALIGN64 u64 calls_done; u64 calls_issued;
    ALIGN64 u32 presents_done; u32 presents_issued;
    s32 behind;
    u64 held_ns;                               /* the game waited here for the drawing, in all */
    u64 present_ns[8];                         /* when the game finished each of the last frames */

    struct rsx_geom_job* jobs;
    ALIGN64 u32 job_head;                      /* published  */
    ALIGN64 u32 job_claim;                     /* taken      */
    ALIGN64 u32 job_tail;                      /* consumed: slots below are free */
    u32 job_done[N_JOBS];                      /* sequence + 1 when finished */
    u32 fence_from;                            /* walker: all below are known done */
    gate jobs_g, done_g;
    int workers;

    /* walker side */
    u32 free_ids[N_HANDLES], n_free;
    u8  is_surface[N_HANDLES];
    u32 view_head[N_HANDLES];                  /* views of a surface, by index into views */
    view_ent views[N_HANDLES]; u32 view_free, n_views;
    u32 depth_snap[N_HANDLES], snap_w[N_HANDLES], snap_h[N_HANDLES];
    rec_draw d;
    rec_tex  t[RSX_BE_MAX_TEXTURES];
    u8  vs[VS_CAP]; u32 vs_bytes;
    u8* ps; u32 ps_bytes, ps_cap;

    /* backend side */
    u32 map[N_HANDLES];
    u8  b_vs[VS_CAP];
    u8* rb; size_t rb_cap;
    u32 swapped;                               /* presents that named another buffer than the frame's own */
    int keep;                                  /* drawing passes of one frame: arrays are kept between them */
} A;

static rsx_draw_backend s_proxy;
/* Backend side: proxy handle to the real one. Another table while an in-between frame is drawn. */
static u32* s_map = A.map;
int rsx_async_active(void) { return A.on; }

/* ---- the ring, walker side ----------------------------------------------- */

static void ring_kick(void);
static void* ring_begin(u32 op, size_t payload)
{
    const u64 size = (sizeof(rec_hdr) + 8u + payload + 15u) & ~(u64)15u;
    u64 at = A.head_local;
    const u64 room = RING_BYTES - (at & (RING_BYTES - 1u));
    const u64 need = size > room ? room + size : size;
    if (at + need - A.tail_seen > RING_BYTES) {
        A.tail_seen = LOAD(&A.tail);
        if (at + need - A.tail_seen > RING_BYTES) {
            ring_kick();
            GATE_WAIT(&A.space, SPIN_NS, at + need - LOAD(&A.tail) <= RING_BYTES);
            A.tail_seen = LOAD(&A.tail);
        }
    }
    if (size > room) {
        rec_hdr* p = (rec_hdr*)(A.ring + (at & (RING_BYTES - 1u)));
        p->op = OP_PAD; p->size = (u32)room;
        at += room;
    }
    rec_hdr* h = (rec_hdr*)(A.ring + (at & (RING_BYTES - 1u)));
    h->op = op; h->size = (u32)size;
    A.head_local = at + size;
    return (u8*)h + 16;
}
static void ring_commit(void)
{
    STORE(&A.head, A.head_local);
    if (A.head_local - A.woken_at >= WAKE_BYTES) {
        A.woken_at = A.head_local;
        gate_wake(&A.work, 1);
    }
}
static void ring_kick(void)                    /* before the walker waits, and at a frame's end */
{
    A.woken_at = A.head_local;
    gate_wake(&A.work, 1);
}
static void call_sync(void (*fn)(void*), void* arg)
{
    rec_call* c = ring_begin(OP_CALL, sizeof *c);
    c->fn = fn; c->arg = arg;
    const u64 want = ++A.calls_issued;
    ring_commit();
    ring_kick();
    GATE_WAIT(&A.sync, SPIN_NS, LOAD(&A.calls_done) >= want);
}

/* ---- handles, walker side ------------------------------------------------ */

static u32 id_new(void)
{
    if (!A.n_free) { static int said; if (!said++) fprintf(stderr, "[rsx async] out of handles\n"); return 0; }
    return A.free_ids[--A.n_free];
}
static void id_free(u32 v) { A.free_ids[A.n_free++] = v; }

static void views_drop(u32 surf)
{
    for (u32 i = A.view_head[surf]; i; ) {
        const u32 next = A.views[i].next;
        if (A.views[i].virt != surf) id_free(A.views[i].virt);
        A.views[i].next = A.view_free; A.view_free = i;
        i = next;
    }
    A.view_head[surf] = 0;
}
static u32 make(u32 op, rec_make m)
{
    const u32 v = id_new();
    if (!v) return 0;
    rec_make* r = ring_begin(op, sizeof *r);
    *r = m; r->virt = v;
    ring_commit();
    return v;
}

/* ---- geometry jobs ------------------------------------------------------- */

/* Buffers of 4 KB << class, shared by all jobs. The workers take them and the render thread gives them back,
 * thousands a frame, so each thread has a small stock of its own and trades with the shared one by the batch:
 * one at a time the lock was a fifth of the workers' work and a quarter of the render thread's. */
#define ROOM_CLASSES 14u
#define ROOM_BATCH   16u
static u32 min_u32(u32 a, u32 b) { return a < b ? a : b; }
typedef struct { void** p; u32 n, cap; } room_shelf;
static struct { pthread_mutex_t mu; room_shelf of[ROOM_CLASSES]; } s_room = { .mu = PTHREAD_MUTEX_INITIALIZER };
static __thread struct { void* p[2u * ROOM_BATCH]; u32 n; } t_room[ROOM_CLASSES];
static u32 room_class(u64 bytes) { return bytes <= 4096u ? 0u : min_u32(ROOM_CLASSES, 52u - (u32)__builtin_clzll(bytes - 1u)); }
static u32 room_batch(u32 c) { return c < 6u ? ROOM_BATCH : 1u; }      /* the large ones are few: not hoarded */
void* rsx_geom_room_get(u64 bytes, u64* cap)
{
    const u32 c = room_class(bytes);
    void* p;
    if (c == ROOM_CLASSES) { p = malloc((size_t)bytes); *cap = p ? bytes : 0; return p; }
    if (!t_room[c].n) {
        room_shelf* r = &s_room.of[c];
        pthread_mutex_lock(&s_room.mu);
        const u32 k = min_u32(r->n, room_batch(c));
        r->n -= k; t_room[c].n = k;
        if (k) memcpy(t_room[c].p, r->p + r->n, k * sizeof(void*));
        pthread_mutex_unlock(&s_room.mu);
    }
    p = t_room[c].n ? t_room[c].p[--t_room[c].n] : malloc((size_t)(4096ull << c));
    *cap = p ? 4096ull << c : 0;
    return p;
}
void rsx_geom_room_put(void** p, u64* cap)
{
    if (!*p) { *cap = 0; return; }
    const u32 c = room_class(*cap);
    if (c == ROOM_CLASSES || (4096ull << c) != *cap) free(*p);
    else {
        const u32 b = room_batch(c);
        if (t_room[c].n >= 2u * b) {                   /* the older half goes back */
            room_shelf* r = &s_room.of[c];
            u32 left = b;
            pthread_mutex_lock(&s_room.mu);
            if (r->n + b > r->cap) {
                void** q = (void**)realloc(r->p, (r->cap + 1024u) * sizeof(void*));
                if (q) { r->p = q; r->cap += 1024u; }
            }
            if (r->n + b <= r->cap) { memcpy(r->p + r->n, t_room[c].p, b * sizeof(void*)); r->n += b; left = 0; }
            pthread_mutex_unlock(&s_room.mu);
            while (left) free(t_room[c].p[--left]);
            t_room[c].n -= b;
            memmove(t_room[c].p, t_room[c].p + b, t_room[c].n * sizeof(void*));
        }
        t_room[c].p[t_room[c].n++] = *p;
    }
    *p = NULL; *cap = 0;
}
/* Who waits for which job (its sequence + 1, 0: nobody): the render thread and the fence. A worker used to wake them after
 * every job, thousands of futex calls a frame, and they mostly went back to sleep. Either the worker sees the wish or
 * the waiter sees the job done: both write first and look after a full fence.
 * RSX_GEOM_WANT=0: wake after every job; 2: that and this by turns of 2 s, to compare. */
static u32 s_want[2];
static int want_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_GEOM_WANT"); v = e && *e ? atoi(e) : 1; }
    return v == 2 ? !(now_ns() / 2000000000ull & 1u) : v;
}
static void job_said(u32 seq1)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const u32 a = __atomic_load_n(&s_want[0], __ATOMIC_RELAXED), b = __atomic_load_n(&s_want[1], __ATOMIC_RELAXED);
    if (a == seq1 || b == seq1 || a == ~0u || b == ~0u) gate_wake(&A.done_g, 8);
}
extern int ps3_try(int) __attribute__((weak));      /* spu_channels.c */
/* Takes the next jobs: one, or up to four while many wait, since most take less time than two threads need to agree on whose turn it is. */
static int job_take(void)
{
    u32 c = LOAD(&A.job_claim);
    s32 left;
    while ((left = (s32)(LOAD(&A.job_head) - c)) > 0) {
        const u32 n = left >= 32 && (!ps3_try || ps3_try(4)) ? 4u : 1u;
        if (__atomic_compare_exchange_n(&A.job_claim, &c, c + n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            for (const u32 end = c + n; c != end; c++) {
                rsx_geom_job_run(&A.jobs[c & (N_JOBS - 1u)]);
                STORE(&A.job_done[c & (N_JOBS - 1u)], c + 1u);
                job_said(c + 1u);
            }
            return 1;
        }
    }
    return 0;
}
static void job_wait(u32 seq, int who)
{
    const u32* d = &A.job_done[seq & (N_JOBS - 1u)];
    while (LOAD(d) != seq + 1u) {
        if (job_take()) continue;                  /* help rather than wait */
        __atomic_store_n(&s_want[who], want_on() && seq + 1u ? seq + 1u : ~0u, __ATOMIC_SEQ_CST);
        GATE_WAIT(&A.done_g, SPIN_NS, LOAD(d) == seq + 1u);
        __atomic_store_n(&s_want[who], 0u, __ATOMIC_RELAXED);
    }
}
static void* worker_main(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "rsx-geom");
    for (;;) {
        if (job_take()) continue;
        GATE_WAIT(&A.jobs_g, ps3_try && ps3_try(2) ? 0 : SPIN_NS, (s32)(LOAD(&A.job_head) - LOAD(&A.job_claim)) > 0);
    }
    return NULL;
}
static struct rsx_geom_job* p_geom_acquire(void* user)
{
    (void)user;
    if (A.job_head - LOAD(&A.job_tail) >= N_JOBS) ring_kick();
    GATE_WAIT(&A.space, SPIN_NS, A.job_head - LOAD(&A.job_tail) < N_JOBS);
    struct rsx_geom_job* const j = &A.jobs[A.job_head & (N_JOBS - 1u)];
    j->queued = 1;
    return j;
}
/* RSX_GEOM_WAKE=<n>: wake a worker at n unclaimed jobs, and the sleeping ones at a fence with work left.
 * Default 0: WAKE_JOBS and no wake at a fence. MotorStorm's tower collapse, two drives each: 30.4 fps with 0,
 * 26.8 with 12, 28.3 with 3 -- the extra wake-ups cost more than the shared work saved. */
static u32 geom_wake_jobs(void)
{
    static int n = -1;
    if (n < 0) { const char* e = getenv("RSX_GEOM_WAKE"); n = e && *e ? atoi(e) : 0; if (n < 0) n = 0; }
    return (u32)n;
}

/* Most jobs are a checksum over geometry that is kept already (rsx_geom_memo.inc), a few microseconds each, and a worker that
 * is woken for a dozen of them costs more going to sleep and coming back than the dozen does: a race had 160 such naps a frame,
 * 5.5 % of all the processor's work, more than the geometry itself. So: one worker for a batch, the next only when that one
 * cannot keep up, and never two calls for the same batch while the first is on its way.
 * RSX_GEOM_BATCH=<first>[,<next>]: how many jobs nobody has taken wake the first worker, and each one after it. */
static void geom_wake_batch(u32 head)
{
    static u32 first, next, called;
    if (!first) {
        const char* e = getenv("RSX_GEOM_BATCH"); unsigned a = 0, b = 0;
        if (e) sscanf(e, "%u,%u", &a, &b);
        next = b ? b : 1024u; first = a ? a : 256u;
    }
    const u32 asleep = __atomic_load_n(&A.jobs_g.sleepers, __ATOMIC_RELAXED);
    if (!asleep) return;
    const u32 want = asleep >= (u32)A.workers ? first : next;
    if (head - LOAD(&A.job_claim) < want || head - called < first) return;
    called = head;
    gate_wake(&A.jobs_g, 1);
}

static void p_geom_fence(void* user)
{
    (void)user;
    /* This thread is about to work through what is left. With several jobs waiting the
     * sleeping workers take a share, so the command stream moves on sooner. */
    if (geom_wake_jobs() && (s32)(A.job_head - LOAD(&A.job_claim)) >= 3) gate_wake(&A.jobs_g, MAX_WORKERS);
    /* The last one first: the jobs are taken in order, so with it most are done, and this sleeps once and not for each. */
    if (A.fence_from != A.job_head && (s32)(LOAD(&A.job_tail) - (A.job_head - 1u)) <= 0 && want_on()) job_wait(A.job_head - 1u, 1);
    for (; A.fence_from != A.job_head; A.fence_from++) {
        /* a consumed slot is done, and may already hold a newer sequence */
        if ((s32)(LOAD(&A.job_tail) - A.fence_from) > 0) continue;
        job_wait(A.fence_from, 1);
    }
}

/* ---- the proxy ----------------------------------------------------------- */

static int p_init(void* user, u32 w, u32 h)
{
    (void)user;
    A.vs_bytes = A.ps_bytes = 0;
    return A.real->init ? A.real->init(A.real->user, w, h) : 0;
}
static void c_shutdown(void* a) { (void)a; if (A.real->shutdown) A.real->shutdown(A.real->user); }
static u32 p_geom_seq(void* user) { (void)user; return A.job_head; }
static int p_geom_passed(void* user, u32 seq)
{
    (void)user;
    while ((s32)(seq - A.fence_from) > 0) {
        const u32 f = A.fence_from;
        if ((s32)(LOAD(&A.job_tail) - f) <= 0 && LOAD(&A.job_done[f & (N_JOBS - 1u)]) != f + 1u) return 0;
        A.fence_from++;
    }
    return 1;
}
static void p_shutdown(void* user) { (void)user; p_geom_fence(NULL); call_sync(c_shutdown, NULL); }
static void c_nop(void* a) { (void)a; }
void rsx_async_flush(void) { if (A.on) call_sync(c_nop, NULL); }
static void c_wait(void* a) { A.real->submit_and_wait(A.real->user, *(u32*)a); }
static void p_submit_and_wait(void* user, u32 reason) { (void)user; call_sync(c_wait, &reason); }

static u32 p_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h, u32 mips, u32 faces,
                            u32 remap, u32 rsx_fmt)
{
    (void)user;
    return make(OP_TEX_CREATE, (rec_make){ .fmt = fmt, .w = w, .h = h, .mips = mips, .faces = faces,
                                           .remap = remap, .rsx_fmt = rsx_fmt });
}
static void upload(u32 op, u32 tex, u32 face, u32 mip, u32 x, u32 y, u32 w, u32 h,
                   const void* src, u32 row_bytes, u32 rows)
{
    const size_t n = (size_t)row_bytes * rows;
    if (!src || !n) return;
    void* heap = NULL;
    if (n > RING_MAX_REC) { heap = malloc(n); if (!heap) return; memcpy(heap, src, n); }
    rec_upload* r = ring_begin(op, sizeof *r + (heap ? 0 : n));
    *r = (rec_upload){ tex, face, mip, x, y, w, h, row_bytes, rows, heap };
    if (!heap) memcpy(r + 1, src, n);
    ring_commit();
}
static void p_texture_upload(void* user, u32 tex, u32 face, u32 mip, u32 w, u32 h,
                             const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    upload(OP_TEX_UPLOAD, tex, face, mip, 0, 0, w, h, src, row_bytes, rows);
}
/* A volume: `faces` carries its depth, `face` the slice. */
static u32 p_texture_create_3d(void* user, rsx_be_format fmt, u32 w, u32 h, u32 depth, u32 mips,
                               u32 remap, u32 rsx_fmt)
{
    (void)user;
    return make(OP_TEX_CREATE_3D, (rec_make){ .fmt = fmt, .w = w, .h = h, .mips = mips, .faces = depth,
                                              .remap = remap, .rsx_fmt = rsx_fmt });
}
static void p_texture_upload_3d(void* user, u32 tex, u32 z, u32 mip, u32 w, u32 h,
                                const void* src, u32 row_bytes)
{
    (void)user;
    upload(OP_TEX_UPLOAD_3D, tex, z, mip, 0, 0, w, h, src, row_bytes, h);
}
static void p_color_target_write(void* user, u32 surf, u32 x, u32 y, u32 w, u32 h,
                                 const void* rows, u32 row_bytes)
{
    (void)user;
    upload(OP_TARGET_WRITE, surf, 0, 0, x, y, w, h, rows, row_bytes, h);
}
static void p_release(void* user, u32 v)
{
    (void)user;
    if (!v || v >= N_HANDLES) return;
    u32* r = ring_begin(OP_RELEASE, 4);
    *r = v;
    ring_commit();
    views_drop(v);
    A.depth_snap[v] = 0;
    id_free(v);                                /* reuse is ordered after the release */
}

struct cc { rsx_be_format fmt; u32 w, h, v, srb, r; const void* seed; };
static void c_color_create(void* a)
{
    struct cc* c = a;
    c->r = A.map[c->v] = A.real->color_target_create(A.real->user, c->fmt, c->w, c->h, c->seed, c->srb);
}
static void c_depth_create(void* a)
{
    struct cc* c = a;
    c->r = A.map[c->v] = A.real->depth_target_create(A.real->user, c->w, c->h);
}
static u32 p_color_create(void* user, rsx_be_format fmt, u32 w, u32 h, const void* seed, u32 srb)
{
    (void)user;
    struct cc c = { fmt, w, h, id_new(), srb, 0, seed };
    if (!c.v) return 0;
    call_sync(c_color_create, &c);
    if (!c.r) { id_free(c.v); return 0; }
    return c.v;
}
static u32 p_depth_create(void* user, u32 w, u32 h)
{
    (void)user;
    struct cc c = { 0, w, h, id_new(), 0, 0, NULL };
    if (!c.v) return 0;
    call_sync(c_depth_create, &c);
    if (!c.r) { id_free(c.v); return 0; }
    return c.v;
}
/* Views live as long as their surface; the engine never releases one. */
static u32 p_surface_view(void* user, u32 surf, u32 remap, u32 fmt)
{
    (void)user;
    if (!surf || surf >= N_HANDLES) return 0;
    for (u32 i = A.view_head[surf]; i; i = A.views[i].next)
        if (A.views[i].remap == remap && A.views[i].fmt == fmt) return A.views[i].virt;
    u32 e = A.view_free;
    if (e) A.view_free = A.views[e].next;
    else if (A.n_views + 1u < N_HANDLES) e = ++A.n_views;
    else return 0;
    const u32 v = make(OP_VIEW, (rec_make){ .surf = surf, .remap = remap, .rsx_fmt = fmt });
    if (!v) { A.views[e].next = A.view_free; A.view_free = e; return 0; }
    A.views[e] = (view_ent){ surf, remap, fmt, v, A.view_head[surf] };
    A.view_head[surf] = e;
    return v;
}
/* The Vulkan backend keeps one snapshot per depth target and refills it; a new
 * size replaces it, which also ends the old proxy handle's object. */
static u32 p_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{
    (void)user;
    const u32 old = A.depth_snap[depth];
    if (old && A.snap_w[depth] == w && A.snap_h[depth] == h) {
        rec_make* r = ring_begin(OP_DEPTH_SNAP, sizeof *r);
        *r = (rec_make){ .virt = old, .surf = depth, .w = w, .h = h };
        ring_commit();
        return old;
    }
    const u32 v = make(OP_DEPTH_SNAP, (rec_make){ .prev = old, .surf = depth, .w = w, .h = h });
    if (!v) return 0;
    A.depth_snap[depth] = v; A.snap_w[depth] = w; A.snap_h[depth] = h;
    return v;
}
static u32 p_color_snapshot(void* user, u32 surf)
{
    (void)user;
    return make(OP_COLOR_SNAP, (rec_make){ .surf = surf });
}
static u32 p_color_subrect(void* user, u32 surf, u32 w, u32 h)
{
    (void)user;
    return w && h ? make(OP_COLOR_SUBRECT, (rec_make){ .surf = surf, .w = w, .h = h }) : 0;
}
struct dac { u32 depth, w, h, fmt, v, r; };
static void c_dac(void* a)
{
    struct dac* c = a;
    c->r = A.map[c->v] = A.real->depth_as_color(A.real->user, A.map[c->depth], c->w, c->h, c->fmt);
}
static u32 p_depth_as_color(void* user, u32 depth, u32 w, u32 h, u32 fmt)
{
    (void)user;
    /* Learn once whether the backend can do this format at all: then every
     * later one is made without waiting. */
    static signed char ok[256];
    signed char* k = &ok[fmt & 0xFFu];
    if (*k < 0) return 0;
    if (*k > 0) return make(OP_DEPTH_AS_COLOR, (rec_make){ .surf = depth, .w = w, .h = h, .rsx_fmt = fmt });
    struct dac c = { depth, w, h, fmt, id_new(), 0 };
    if (!c.v) return 0;
    call_sync(c_dac, &c);
    /* The backend may not batch yet on the very first draws: only a format it
     * never converts is remembered as such. */
    if (c.r) *k = 1; else if (fmt != RSX_TEX_FMT_A8R8G8B8) *k = -1;
    if (!c.r) { id_free(c.v); return 0; }
    return c.v;
}
static void c_rg16f(void* a)
{
    struct dac* c = a;
    c->r = A.map[c->v] = A.real->color_as_rg16f(A.real->user, A.map[c->depth], c->w, c->h);
}
static u32 p_color_as_rg16f(void* user, u32 surf, u32 w, u32 h)
{
    (void)user;
    static int ok;
    if (ok) return make(OP_RG16F, (rec_make){ .surf = surf, .w = w, .h = h });
    struct dac c = { surf, w, h, 0, id_new(), 0 };
    if (!c.v) return 0;
    call_sync(c_rg16f, &c);
    if (!c.r) { id_free(c.v); return 0; }
    ok = 1;
    return c.v;
}

struct pc { const char *vs, *ps; const rsx_be_render_state* rs; const rsx_vertex_layout_plan* l;
            u32 stride; rsx_be_format fmt; u32 n, r; };
static void c_pipe(void* a)
{
    struct pc* c = a;
    c->r = A.real->pipeline_create(A.real->user, c->vs, c->ps, c->rs, c->l, c->stride, c->fmt, c->n);
}
static u32 p_pipeline_create(void* user, const char* vs, const char* ps, const rsx_be_render_state* rs,
                             const rsx_vertex_layout_plan* l, u32 stride, rsx_be_format fmt, u32 n)
{
    (void)user;
    /* Without waiting for the ring: draws ahead of this may be waiting for
     * their own shaders, and then nothing would translate in parallel. */
    if (A.real->pipeline_create_direct)
        return A.real->pipeline_create(A.real->user, vs, ps, rs, l, stride, fmt, n);
    struct pc c = { vs, ps, rs, l, stride, fmt, n, 0 };
    call_sync(c_pipe, &c);
    return c.r;                                /* pipelines keep the real handles */
}
static void c_pipe_release(void* a) { A.real->pipeline_release(A.real->user, *(u32*)a); }
static void p_pipeline_release(void* user, u32 p) { (void)user; call_sync(c_pipe_release, &p); }

static void p_bind_targets(void* user, const u32* s, u32 n, u32 depth)
{
    (void)user;
    if (n > RSX_BE_MAX_COLOR_TARGETS) n = RSX_BE_MAX_COLOR_TARGETS;
    A.d.n_targets = n; A.d.depth = depth;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++) A.d.targets[i] = i < n ? s[i] : 0;
}
static void p_bind_pipeline(void* user, u32 p) { (void)user; A.d.pipeline = p; }

static void vs_send(const u8* p, u32 lo, u32 hi, u32 bytes)
{
    memcpy(A.vs + lo, p + lo, hi - lo);
    rec_const* r = ring_begin(OP_VSCONST, sizeof *r + (hi - lo));
    *r = (rec_const){ lo, hi, bytes };
    memcpy(r + 1, p + lo, hi - lo);
    ring_commit();
}
/* Only the 64-byte blocks that changed travel, in runs; a gap of a few blocks is cheaper to send
 * than to split at. The camera, the bones and the object change at different rates, and a run over
 * all of them would make every draw look like it had new bones (rsx_between.inc). */
static void p_bind_vs(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (bytes > VS_CAP) bytes = VS_CAP;
    const u8* p = data;
    if (bytes != A.vs_bytes) { A.vs_bytes = bytes; vs_send(p, 0, bytes, bytes); return; }
    enum { NONE = 0xFFFFFFFFu, GAP = 192u };
    u32 lo = NONE, hi = 0;
    for (u32 at = 0; at < bytes; at += 64u) {
        const u32 n = bytes - at < 64u ? bytes - at : 64u;
        if (!memcmp(p + at, A.vs + at, n)) continue;
        if (lo != NONE && at - hi > GAP) { vs_send(p, lo, hi, bytes); lo = NONE; }
        if (lo == NONE) lo = at;
        hi = at + n;
    }
    if (lo != NONE) vs_send(p, lo, hi, bytes);
}
/* p_bind_vs that looks only at the blocks named; what it sends is the same. */
static void p_bind_vs_changed(void* user, const void* data, u32 bytes, const u64* blocks)
{
    if (bytes != A.vs_bytes || bytes > VS_CAP) { p_bind_vs(user, data, bytes); return; }
    const u8* p = data;
    enum { NONE = 0xFFFFFFFFu, GAP = 192u };
    u32 lo = NONE, hi = 0;
    for (u32 w = 0; w * 4096u < bytes; w++)
        for (u64 m = blocks[w]; m; m &= m - 1u) {
            const u32 at = w * 4096u + (u32)__builtin_ctzll(m) * 64u;
            if (at >= bytes) break;
            const u32 n = bytes - at < 64u ? bytes - at : 64u;
            if (!memcmp(p + at, A.vs + at, n)) continue;
            if (lo != NONE && at - hi > GAP) { vs_send(p, lo, hi, bytes); lo = NONE; }
            if (lo == NONE) lo = at;
            hi = at + n;
        }
    if (lo != NONE) vs_send(p, lo, hi, bytes);
    static int check = -1; static u32 seen, wrong;             /* RSX_PROG_MEMO=2, as in rsx_draw_engine.c */
    if (check < 0) { const char* e = getenv("RSX_PROG_MEMO"); check = e && atoi(e) == 2; }
    if (check) {
        if (memcmp(p, A.vs, bytes) && wrong++ < 20u) fprintf(stderr, "[rsx memo] sent constants differ\n");
        if (!(++seen % 200000u)) fprintf(stderr, "[rsx memo] constants: %u binds, %u wrong\n", seen, wrong);
    }
}
static void p_bind_ps(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (bytes == A.ps_bytes && !memcmp(A.ps, data, bytes)) return;
    if (bytes > A.ps_cap) {
        u8* n = realloc(A.ps, bytes);
        if (!n) return;
        A.ps = n; A.ps_cap = bytes;
    }
    memcpy(A.ps, data, bytes);
    A.ps_bytes = bytes;
    rec_const* r = ring_begin(OP_PSCONST, sizeof *r + bytes);
    *r = (rec_const){ 0, bytes, bytes };
    memcpy(r + 1, data, bytes);
    ring_commit();
}
static void p_bind_textures(void* user, const u32* tex, const rsx_be_sampler_desc* s, u32 mask)
{
    (void)user;
    A.d.tex_mask = mask;
    for (u32 m = mask, n = 0; m; m &= m - 1u, n++) {
        const u32 u = (u32)__builtin_ctz(m);
        A.t[n].virt = tex[u];
        A.t[n].samp = s[u];
    }
}
static void p_bind_vtextures(void* user, const u32* tex, const rsx_be_sampler_desc* s, u32 mask)
{
    (void)user; (void)tex; (void)s;
    A.d.vtex_mask = mask;
}
static void p_viewport(void* user, float x, float y, float w, float h)
{
    (void)user; A.d.vp[0] = x; A.d.vp[1] = y; A.d.vp[2] = w; A.d.vp[3] = h;
}
static void p_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{
    (void)user; A.d.sc[0] = x; A.d.sc[1] = y; A.d.sc[2] = w; A.d.sc[3] = h;
}
static void p_stencil(void* user, u32 ref) { (void)user; A.d.stencil_ref = ref; }
static void p_bounds(void* user, float a, float b) { (void)user; A.d.bounds[0] = a; A.d.bounds[1] = b; }
static void p_bias(void* user, float slope, float units, u32 bits)
{
    (void)user; A.d.bias[0] = slope; A.d.bias[1] = units; A.d.bias_bits = bits;
}
static void emit_draw(void)
{
    const u32 nt = (u32)__builtin_popcount(A.d.tex_mask);
    rec_draw* r = ring_begin(OP_DRAW, sizeof *r + nt * sizeof(rec_tex));
    *r = A.d;
    memcpy(r + 1, A.t, nt * sizeof(rec_tex));
    ring_commit();
}
static void p_draw(void* user, rsx_topology topo, const void* v, u32 nv, u32 stride, const u32* ix, u32 ni)
{
    (void)user;
    const size_t vb = (size_t)nv * stride, ib = ix ? (size_t)ni * 4u : 0;
    u8* copy = malloc(vb + ib + 1u);
    if (!copy) return;
    memcpy(copy, v, vb);
    if (ib) memcpy(copy + vb, ix, ib);
    A.d.job = NULL; A.d.topology = topo;
    A.d.verts = copy; A.d.indices = ib ? copy + vb : NULL;
    A.d.vertex_count = nv; A.d.stride = stride; A.d.index_count = ni;
    emit_draw();
}
static void p_draw_geom(void* user, rsx_topology topo, struct rsx_geom_job* job)
{
    (void)user;
    const u32 seq = A.job_head;
    A.d.job = job; A.d.job_seq = seq; A.d.topology = topo;
    STORE(&A.job_head, seq + 1u);
    const u32 wake = geom_wake_jobs();
    if (!wake && (!ps3_try || ps3_try(3))) geom_wake_batch(seq + 1u);
    else if (seq + 1u - LOAD(&A.job_claim) >= (wake ? wake : WAKE_JOBS)) gate_wake(&A.jobs_g, 1);
    emit_draw();
}

static void clear(u32 op, rec_clear c)
{
    rec_clear* r = ring_begin(op, sizeof *r);
    *r = c;
    ring_commit();
}
static void p_clear_color(void* user, u32 s, const float c[4])
{
    (void)user; clear(OP_CLEAR_COLOR, (rec_clear){ .obj = s, .v = { c[0], c[1], c[2], c[3] } });
}
static void p_clear_color_rect(void* user, u32 s, const float c[4], u32 x, u32 y, u32 w, u32 h)
{
    (void)user; clear(OP_CLEAR_COLOR, (rec_clear){ .obj = s, .rect = 1, .v = { c[0], c[1], c[2], c[3] }, .r = { x, y, w, h } });
}
static void p_clear_depth(void* user, u32 d, u32 flags, float v, u8 st)
{
    (void)user; clear(OP_CLEAR_DEPTH, (rec_clear){ .obj = d, .flags = flags, .stencil = st, .v = { v } });
}
static void p_clear_depth_rect(void* user, u32 d, u32 flags, float v, u8 st, u32 x, u32 y, u32 w, u32 h)
{
    (void)user; clear(OP_CLEAR_DEPTH, (rec_clear){ .obj = d, .flags = flags, .stencil = st, .rect = 1, .v = { v }, .r = { x, y, w, h } });
}
static void p_blit(void* user, u32 src, u32 sx, u32 sy, u32 sw, u32 sh,
                   u32 dst, u32 dx, u32 dy, u32 dw, u32 dh, int linear)
{
    (void)user;
    rec_blit* r = ring_begin(OP_BLIT, sizeof *r);
    *r = (rec_blit){ src, { sx, sy, sw, sh }, dst, { dx, dy, dw, dh }, linear };
    ring_commit();
}
static void p_present(void* user, u32 surf)
{
    (void)user;
    u32* r = ring_begin(OP_PRESENT, 4);
    *r = surf;
    STORE(&A.present_ns[A.presents_issued & 7u], now_ns());
    const u32 n = ++A.presents_issued;
    ring_commit();
    ring_kick();
    /* At most one whole frame behind (two with in-between frames, which are drawn while the
     * next one is being made): latency stays bounded. */
    if ((s32)(n - LOAD(&A.presents_done)) > A.behind) {
        const u64 t0 = now_ns();
        GATE_WAIT(&A.sync, SPIN_NS, (s32)(n - LOAD(&A.presents_done)) <= A.behind);
        STORE(&A.held_ns, A.held_ns + (now_ns() - t0));
    }
}

struct rb { u32 s, x, y, w, h, pitch; void* out; int r; int kind; };
static void c_rb(void* a)
{
    struct rb* c = a;
    const rsx_draw_backend* b = A.real;
    if (c->kind == 0) b->readback(b->user, A.map[c->s], c->x, c->y, c->w, c->h, c->out, c->pitch);
    else if (c->kind == 1) c->r = b->depth_readback(b->user, A.map[c->s], c->x, c->y, c->w, c->h, c->out, c->pitch);
    else c->r = b->try_guest_color_readback(b->user, A.map[c->s], c->x, c->y, c->w, c->h, c->out, c->pitch);
}
static void p_readback(void* user, u32 s, u32 x, u32 y, u32 w, u32 h, void* out, u32 pitch)
{
    (void)user; struct rb c = { s, x, y, w, h, pitch, out, 0, 0 }; call_sync(c_rb, &c);
}
static int p_depth_readback(void* user, u32 s, u32 x, u32 y, u32 w, u32 h, float* out, u32 pitch)
{
    (void)user; struct rb c = { s, x, y, w, h, pitch, out, -1, 1 }; call_sync(c_rb, &c); return c.r;
}
static int p_try_readback(void* user, u32 s, u32 x, u32 y, u32 w, u32 h, void* out, u32 pitch)
{
    (void)user; struct rb c = { s, x, y, w, h, pitch, out, 0, 2 }; call_sync(c_rb, &c); return c.r;
}
static void p_readback_later(void* user, u32 s, u32 x, u32 y, u32 w, u32 h, u32 bpp,
                             void (*done)(const void*, u8*), const void* ctx, u32 ctx_bytes)
{
    (void)user;
    rec_readback* r = ring_begin(OP_READBACK, sizeof *r);
    r->surf = s; r->x = x; r->y = y; r->w = w; r->h = h; r->bpp = bpp; r->done = done;
    memcpy(r->ctx, ctx, ctx_bytes < sizeof r->ctx ? ctx_bytes : sizeof r->ctx);
    ring_commit();
}

typedef struct { void (*done)(u32, u32); u32 key; } rec_tally;       /* done NULL: the count begins */
static void tally(void (*done)(u32, u32), u32 key)
{
    rec_tally* r = ring_begin(OP_TALLY, sizeof *r);
    r->done = done; r->key = key;
    ring_commit();
}
static void p_count_begin(void* user) { (void)user; tally(NULL, 0); }
static void p_count_end(void* user, void (*done)(u32, u32), u32 key) { (void)user; tally(done, key); }

/* ---- the backend thread -------------------------------------------------- */

/* A.b_vs and F.o_vs change only right before the next bind. */
static void bind_vs(const void* data, u32 bytes)
{
    const rsx_draw_backend* b = A.real;
    if (b->bind_vs_constants_ref) b->bind_vs_constants_ref(b->user, data, bytes);
    else b->bind_vs_constants(b->user, data, bytes);
}
/* `instead`: other vertices of the same number; `consume`: the last use of the record. */
static void do_draw(rec_draw* d, const void* instead, int consume)
{
    const rsx_draw_backend* b = A.real;
    void* u = b->user;
    const void* verts = d->verts; const u32* indices = d->indices;
    u32 nv = d->vertex_count, stride = d->stride, ni = d->index_count;
    if (d->job) {
        job_wait(d->job_seq, 0);
        const struct rsx_geom_job* j = d->job;
        verts = j->verts; stride = j->layout.stride; nv = j->ok ? j->uploaded : 0;
        ni = j->n_index; indices = ni ? j->indices : NULL;
        if (instead) verts = instead;
    }
    if (nv) {
        u32 rt[RSX_BE_MAX_COLOR_TARGETS], tex[RSX_BE_MAX_TEXTURES] = {0};
        rsx_be_sampler_desc samp[RSX_BE_MAX_TEXTURES];
        const rec_tex* t = (const rec_tex*)(d + 1);
        for (u32 i = 0; i < d->n_targets; i++) rt[i] = s_map[d->targets[i]];
        for (u32 m = d->tex_mask; m; m &= m - 1u, t++) {
            const u32 k = (u32)__builtin_ctz(m);
            tex[k] = s_map[t->virt]; samp[k] = t->samp;
        }
        b->bind_targets(u, rt, d->n_targets, s_map[d->depth]);
        b->bind_pipeline(u, d->pipeline);
        b->bind_textures(u, tex, samp, d->tex_mask);
        if (d->vtex_mask) b->bind_vertex_textures(u, tex, samp, d->vtex_mask);
        b->set_viewport(u, d->vp[0], d->vp[1], d->vp[2], d->vp[3]);
        b->set_scissor(u, d->sc[0], d->sc[1], d->sc[2], d->sc[3]);
        b->set_stencil_ref(u, d->stencil_ref);
        if (b->set_depth_bounds) b->set_depth_bounds(u, d->bounds[0], d->bounds[1]);
        if (b->set_depth_bias) b->set_depth_bias(u, d->bias[0], d->bias[1], d->bias_bits);
        if (d->job && d->job->memo && !instead && b->draw_home)
            b->draw_home(u, (rsx_topology)d->topology, verts, nv, stride, indices, ni, rsx_geom_memo_home(d->job->memo));
        else if (A.keep && !instead) b->draw_kept(u, (rsx_topology)d->topology, verts, nv, stride, indices, ni, d->kept);
        else b->draw(u, (rsx_topology)d->topology, verts, nv, stride, indices, ni);
    }
    if (!consume) return;
    if (d->job) {
        /* Thousands of slots: the room goes back to be shared, not kept by each of them. */
        struct rsx_geom_job* j = d->job;
        u64 ic = (u64)j->index_cap * 4u;
        if (j->memo) { rsx_geom_memo_drop(j->memo); j->memo = NULL; j->verts = NULL; j->indices = NULL; j->verts_cap = 0; ic = 0; }
        rsx_geom_room_put((void**)&j->verts, &j->verts_cap);
        rsx_geom_room_put((void**)&j->indices, &ic); j->index_cap = 0;
        STORE(&A.job_tail, d->job_seq + 1u);
        if (!((d->job_seq + 1u) & 63u)) gate_wake(&A.space, 1);
    }
    else free(d->verts);
}
/* ---- RSX_MATCH_STATS=<frames>: how well neighbouring frames' draws match ---
 * The groundwork for drawing in-between frames: which draws of a frame also
 * stood in the last one, and which constants moved between the two. */
#define MS_MAX 8192u
typedef struct { u64 key; u32 vs, ps_hash, used; } ms_draw;
static struct {
    int every; u32 frame, n[2], ops[OP_COUNT], calls[8];
    ms_draw* d[2]; u8* vs[2];
    u64 draws, matched, moved, spun, frames, vs_bytes, ps_changed; u32 reg[RSX_DSP_NUM_CONSTANTS + 2];
    u32 bad_pipe[4096];
} M;
static u64 ms_hash(u64 h, u64 v) { h ^= v; h *= 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
static u64 ms_key(const rec_draw* d)
{
    u64 h = ms_hash(0x1234567u, d->pipeline);
    h = ms_hash(h, d->topology);
    h = ms_hash(h, d->depth); h = ms_hash(h, d->targets[0]);
    if (d->job) {
        const struct rsx_geom_job* j = d->job;
        for (u32 i = 0; i < j->n_arr; i++) h = ms_hash(h, ((u64)j->arr[i].first << 32) | j->arr[i].count);
        for (u32 i = 0; i < j->n_idx; i++) h = ms_hash(h, ((u64)j->idx[i].first << 32) | j->idx[i].count);
        if (j->n_idx) { h = ms_hash(h, j->ia.offset); h = ms_hash(h, j->base_index); }
        for (u32 i = 0; i < j->layout.count; i++) h = ms_hash(h, j->plan.attr[j->layout.attrs[i]].desc.offset);
    } else h = ms_hash(h, d->vertex_count);
    return h;
}
static void ms_note_draw(const rec_draw* d, u32 ps_hash)
{
    const u32 f = M.frame & 1u;
    if (M.n[f] == MS_MAX) return;
    ms_draw* m = &M.d[f][M.n[f]];
    *m = (ms_draw){ ms_key(d), M.n[f], ps_hash, 0 };
    memcpy(M.vs[f] + (size_t)M.n[f] * VS_CAP, A.b_vs, VS_CAP);
    M.n[f]++;
}
static void ms_frame(void)
{
    const u32 f = M.frame & 1u, o = f ^ 1u;
    if (M.frame && M.n[f] > 200u) {
        M.frames++; M.draws += M.n[f];
        for (u32 i = 0; i < M.n[f]; i++) {
            const float* c = (const float*)(M.vs[f] + (size_t)i * VS_CAP);
            float best = 1e30f; ms_draw* hit = NULL;
            for (u32 k = 0; k < M.n[o]; k++) {
                ms_draw* q = &M.d[o][k];
                if (q->key != M.d[f][i].key || q->used) continue;
                const float* p = (const float*)(M.vs[o] + (size_t)k * VS_CAP);
                float e = 0;
                for (u32 x = 256 * 4; x < 260 * 4; x++) { const float t = c[x] - p[x]; e += t < 0 ? -t : t; }
                if (!(e >= best)) { best = e; hit = q; }
            }
            if (!hit) { M.bad_pipe[(M.d[f][i].key >> 7) & 4095u]++; continue; }
            hit->used = 1; M.matched++;
            const float* p = (const float*)(M.vs[o] + (size_t)hit->vs * VS_CAP);
            if (memcmp(c + 256 * 4, p + 256 * 4, 64)) M.moved++;
            float turn = 0;
            for (u32 x = 0; x < 12; x++) { const float t = c[1024 + x] - p[1024 + x]; const float a = t < 0 ? -t : t; if (a > turn) turn = a; }
            if (turn > 0.5f) M.spun++;
            for (u32 x = 0; x < RSX_DSP_NUM_CONSTANTS + 2u; x++) M.reg[x] += memcmp(c + x * 4, p + x * 4, 16) != 0;
            M.ps_changed += hit->ps_hash != M.d[f][i].ps_hash;
        }
    }
    M.frame++;
    M.n[o] = 0;
    for (u32 k = 0; k < M.n[f]; k++) M.d[f][k].used = 0;
    if (M.frames < (u64)M.every || !M.draws) return;
    const double n = (double)M.frames;
    fprintf(stderr, "[match] %.0f draws/frame, matched %.1f%%, moved world %.1f%%, spun %.2f%%, ps constants changed %.1f%%, vs bytes %.0f KB/frame\n",
            M.draws / n, 100.0 * M.matched / M.draws, 100.0 * M.moved / M.draws, 100.0 * M.spun / M.draws,
            100.0 * M.ps_changed / M.draws, M.vs_bytes / n / 1024);
    fprintf(stderr, "[match] ops/frame:");
    for (u32 i = 0; i < OP_COUNT; i++) if (M.ops[i]) fprintf(stderr, " %u:%.1f", i, M.ops[i] / n);
    fprintf(stderr, "; calls:");
    for (u32 i = 0; i < 8; i++) fprintf(stderr, " %.1f", M.calls[i] / n);
    fprintf(stderr, "\n[match] registers changed (%% of matched):");
    for (u32 x = 0; x < RSX_DSP_NUM_CONSTANTS + 2u; x++)
        if (M.reg[x] * 200ull > M.matched) fprintf(stderr, " %u:%.0f", x, 100.0 * M.reg[x] / M.matched);
    fprintf(stderr, "\n");
    M.draws = M.matched = M.moved = M.spun = M.frames = M.vs_bytes = M.ps_changed = 0;
    memset(M.ops, 0, sizeof M.ops); memset(M.calls, 0, sizeof M.calls); memset(M.reg, 0, sizeof M.reg);
}
static void c_color_create(void* a);
static void c_depth_create(void* a);
static void ms_op(u32 op, const void* p)
{
    static u32 ps_hash;
    if (!M.d[0]) for (u32 i = 0; i < 2; i++) { M.d[i] = calloc(MS_MAX, sizeof(ms_draw)); M.vs[i] = malloc((size_t)MS_MAX * VS_CAP); }
    M.ops[op]++;
    if (op == OP_CALL) {
        void (*fn)(void*) = ((const rec_call*)p)->fn;
        M.calls[fn == c_wait ? 0 : fn == c_rb ? 1 : fn == c_nop ? 2 : fn == c_dac ? 3 : fn == c_rg16f ? 4
                : fn == c_pipe ? 5 : fn == c_color_create || fn == c_depth_create ? 6 : 7]++;
    } else if (op == OP_VSCONST) M.vs_bytes += ((const rec_const*)p)->hi - ((const rec_const*)p)->lo;
    else if (op == OP_PSCONST) {
        const rec_const* r = p; const u32* w = (const u32*)(r + 1);
        u64 h = 0; for (u32 i = 0; i < r->bytes / 4u; i++) h = ms_hash(h, w[i]);
        ps_hash = (u32)h;
    } else if (op == OP_DRAW) ms_note_draw(p, ps_hash);
    else if (op == OP_PRESENT) ms_frame();
}
static void do_readback(const rec_readback* r)
{
    const rsx_draw_backend* b = A.real;
    const size_t need = (size_t)r->w * r->h * r->bpp;
    if (b->readback_defer && b->readback_defer(b->user, s_map[r->surf], r->x, r->y, r->w, r->h, r->bpp, r->done, r->ctx, sizeof r->ctx)) return;
    if (need > A.rb_cap) { u8* n = realloc(A.rb, need); if (!n) return; A.rb = n; A.rb_cap = need; }
    int st = b->try_guest_color_readback
        ? b->try_guest_color_readback(b->user, s_map[r->surf], r->x, r->y, r->w, r->h, A.rb, r->w * r->bpp) : 0;
    if (st < 0) return;
    if (!st) {
        b->submit_and_wait(b->user, RSX_BE_FLUSH_GUEST_REFERENCE);
        b->readback(b->user, s_map[r->surf], r->x, r->y, r->w, r->h, A.rb, r->w * r->bpp);
    }
    r->done(r->ctx, A.rb);
}
static void run(u32 op, void* p)
{
    const rsx_draw_backend* b = A.real;
    void* u = b->user;
    const rec_make* m = p;
    const rec_clear* c = p;
    rec_upload* up = p;
    if (__builtin_expect(M.every > 0, 0)) ms_op(op, p);
    switch (op) {
    case OP_CALL: ((rec_call*)p)->fn(((rec_call*)p)->arg);
        STORE(&A.calls_done, A.calls_done + 1u); gate_wake(&A.sync, 1); break;
    case OP_DRAW: do_draw(p, NULL, 1); break;
    case OP_VSCONST: { const rec_const* r = p;
        memcpy(A.b_vs + r->lo, r + 1, r->hi - r->lo);
        bind_vs(A.b_vs, r->bytes); break; }
    case OP_PSCONST: { const rec_const* r = p; b->bind_ps_constants(u, r + 1, r->bytes); break; }
    case OP_CLEAR_COLOR:
        if (c->rect) b->clear_color_rect(u, s_map[c->obj], c->v, c->r[0], c->r[1], c->r[2], c->r[3]);
        else b->clear_color(u, s_map[c->obj], c->v);
        break;
    case OP_CLEAR_DEPTH:
        if (c->rect) b->clear_depth_stencil_rect(u, s_map[c->obj], c->flags, c->v[0], (u8)c->stencil, c->r[0], c->r[1], c->r[2], c->r[3]);
        else b->clear_depth_stencil(u, s_map[c->obj], c->flags, c->v[0], (u8)c->stencil);
        break;
    case OP_TEX_CREATE:
        s_map[m->virt] = b->texture_create(u, (rsx_be_format)m->fmt, m->w, m->h, m->mips, m->faces, m->remap, m->rsx_fmt); break;
    case OP_TEX_UPLOAD:
        b->texture_upload(u, s_map[up->tex], up->face, up->mip, up->w, up->h, up->heap ? up->heap : (void*)(up + 1), up->row_bytes, up->rows);
        free(up->heap); break;
    case OP_TEX_CREATE_3D:
        s_map[m->virt] = b->texture_create_3d(u, (rsx_be_format)m->fmt, m->w, m->h, m->faces, m->mips, m->remap, m->rsx_fmt); break;
    case OP_TEX_UPLOAD_3D:
        b->texture_upload_3d(u, s_map[up->tex], up->face, up->mip, up->w, up->h, up->heap ? up->heap : (void*)(up + 1), up->row_bytes);
        free(up->heap); break;
    case OP_TARGET_WRITE:
        b->color_target_write(u, s_map[up->tex], up->x, up->y, up->w, up->h, up->heap ? up->heap : (void*)(up + 1), up->row_bytes);
        free(up->heap); break;
    case OP_RELEASE: { const u32 v = *(u32*)p; const u32 h = s_map[v]; s_map[v] = 0;
        if (h) b->texture_release(u, h); break; }     /* one release for every kind of object */
    case OP_VIEW: { const u32 v = b->surface_view(u, s_map[m->surf], m->remap, m->rsx_fmt);
        s_map[m->virt] = v ? v : s_map[m->surf]; break; }
    case OP_DEPTH_SNAP: if (m->prev) s_map[m->prev] = 0;
        s_map[m->virt] = b->depth_snapshot(u, s_map[m->surf], m->w, m->h); break;
    case OP_COLOR_SNAP:     s_map[m->virt] = b->color_snapshot(u, s_map[m->surf]); break;
    case OP_COLOR_SUBRECT:  s_map[m->virt] = b->color_subrect(u, s_map[m->surf], m->w, m->h); break;
    case OP_DEPTH_AS_COLOR: s_map[m->virt] = b->depth_as_color(u, s_map[m->surf], m->w, m->h, m->rsx_fmt); break;
    case OP_RG16F:          s_map[m->virt] = b->color_as_rg16f(u, s_map[m->surf], m->w, m->h); break;
    case OP_BLIT: { const rec_blit* r = p;
        b->color_target_blit(u, s_map[r->src], r->s[0], r->s[1], r->s[2], r->s[3],
                             s_map[r->dst], r->d[0], r->d[1], r->d[2], r->d[3], r->linear); break; }
    case OP_PRESENT: b->present(u, s_map[*(u32*)p]);
        STORE(&A.presents_done, A.presents_done + 1u); gate_wake(&A.sync, 1); break;
    case OP_READBACK: do_readback(p); break;
    case OP_TALLY: { const rec_tally* r = p; if (r->done) b->count_end(u, r->done, r->key); else b->count_begin(u); break; }
    default: break;
    }
}
/* MotorStorm asks for the flip of the buffer before the one it has just finished, so the surface a
 * present names holds the last frame, and every picture of this one would look the same. Show the
 * display buffer (one some present has named) this frame drew into last; that is a frame sooner, too.
 * PS3RECOMP_PRESENT_NAMED=1: as asked. */
static u8 s_display[N_HANDLES]; static u32 s_drawn;
static void note_display(u32 op, void* p)
{
    static int named = -1;
    if (named < 0) { const char* e = getenv("PS3RECOMP_PRESENT_NAMED"); named = e && *e == '1'; }
    if (named) return;
    u32 v = 0;
    if (op == OP_DRAW) v = ((const rec_draw*)p)->targets[0];
    else if (op == OP_BLIT) v = ((const rec_blit*)p)->dst;
    else if (op == OP_RELEASE) { s_display[*(const u32*)p] = 0; if (s_drawn == *(const u32*)p) s_drawn = 0; }
    else if (op == OP_PRESENT) {
        s_display[*(const u32*)p] = 1;
        if (s_drawn && s_drawn != *(const u32*)p) { *(u32*)p = s_drawn; A.swapped++; }
        s_drawn = 0;
    }
    if (v && s_display[v]) s_drawn = v;
}
#include "rsx_between.inc"
#include "rsx_warp.inc"

static void* backend_main(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "rsx-backend");
    if (!wp_init() && fg_init()) return fg_main();
    u64 tail = 0; int warp = 0;
    { const char* e = getenv("RSX_MATCH_STATS"); M.every = e ? atoi(e) : 0; }
    for (;;) {
        if (W.group && LOAD(&A.head) == tail) { wp_flush(); STORE(&A.tail, tail); gate_wake(&A.space, 1); }     /* the walker may wait for it */
        GATE_WAIT(&A.work, SPIN_NS, LOAD(&A.head) != tail);
        const u64 head = LOAD(&A.head);
        while (tail != head) {
            rec_hdr* h = (rec_hdr*)(A.ring + (tail & (RING_BYTES - 1u)));
            const u32 size = h->size;
            if (warp) {
                if (h->op != OP_PAD) note_display(h->op, (u8*)h + 16);
                const int held = wp_see(h->op, (u8*)h + 16, tail, size);
                tail += size;
                if (!held) STORE(&A.tail, tail);
                continue;
            }
            if (h->op != OP_PAD) {
                /* RSX_SLOW_MS=<n>: name every command that holds the backend that long. */
                static int slow = -1;
                note_display(h->op, (u8*)h + 16);
                if (slow < 0) { const char* e = getenv("RSX_SLOW_MS"); slow = e ? atoi(e) : 0; }
                if (!slow) run(h->op, (u8*)h + 16);
                else {
                    const u64 t0 = now_ns();
                    void* const fn = h->op == OP_CALL ? (void*)((rec_call*)((u8*)h + 16))->fn : NULL;
                    const u32 op = h->op;
                    run(op, (u8*)h + 16);
                    const u64 dt = now_ns() - t0;
                    if (dt >= (u64)slow * 1000000u)
                        fprintf(stderr, "[rsx slow] %.1f ms op=%u present=%u%s%s\n", dt / 1e6, op, A.presents_done,
                                fn == (void*)c_pipe ? " pipeline_create" : "", fn && fn != (void*)c_pipe ? " call" : "");
                }
            }
            tail += size;
            if (h->op == OP_PRESENT && W.on) warp = wp_ready();
            STORE(&A.tail, tail);
        }
        gate_wake(&A.space, 1);
    }
    return NULL;
}

/* ---- setup --------------------------------------------------------------- */

const rsx_draw_backend* rsx_async_wrap(const rsx_draw_backend* real)
{
    const char* e = getenv("RSX_ASYNC");
    if (!real || (e && *e == '0')) return real;
    /* What the proxy cannot carry in order stays on the direct path. */
    if (!real->submit_and_wait || !real->texture_release ||
        !real->bind_vertex_textures || !real->set_stencil_ref)
        return real;
    if (!A.started) {
        { const char* g = getenv("PS3RECOMP_FRAME_GEN"); A.behind = g && atoi(g) >= 2 ? 2 : 1; }
        A.ring = mmap(NULL, RING_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        A.jobs = calloc(N_JOBS, sizeof *A.jobs);
        if (A.ring == MAP_FAILED || !A.jobs) return real;
        for (u32 i = N_HANDLES - 1u; i; i--) A.free_ids[A.n_free++] = i;
        A.real = real;
        const char* n = getenv("RSX_GEOM_THREADS");
        int want = n ? atoi(n) : 2;
        if (want < 0) want = 0;
        if (want > MAX_WORKERS) want = MAX_WORKERS;
        pthread_t t;
        if (pthread_create(&t, NULL, backend_main, NULL)) return real;
        pthread_detach(t);
        for (int i = 0; i < want; i++)
            if (!pthread_create(&t, NULL, worker_main, NULL)) { pthread_detach(t); A.workers++; }
        A.started = 1;
    }
    A.real = real;
    s_proxy = (rsx_draw_backend){
        .init = p_init, .shutdown = p_shutdown, .submit_and_wait = p_submit_and_wait,
        .texture_create = p_texture_create, .texture_upload = p_texture_upload, .texture_release = p_release,
        .texture_create_3d = real->texture_create_3d ? p_texture_create_3d : NULL,
        .texture_upload_3d = real->texture_upload_3d ? p_texture_upload_3d : NULL,
        .color_target_create = p_color_create, .color_target_release = p_release,
        .color_target_write = real->color_target_write ? p_color_target_write : NULL,
        .surface_view = real->surface_view ? p_surface_view : NULL,
        .depth_target_create = p_depth_create, .depth_target_release = p_release,
        .depth_snapshot = real->depth_snapshot ? p_depth_snapshot : NULL,
        .pipeline_create = p_pipeline_create, .pipeline_release = p_pipeline_release,
        .bind_targets = p_bind_targets, .bind_pipeline = p_bind_pipeline,
        .bind_vs_constants_changed = p_bind_vs_changed,
        .bind_vs_constants = p_bind_vs, .bind_ps_constants = p_bind_ps,
        .bind_textures = p_bind_textures, .bind_vertex_textures = p_bind_vtextures,
        .set_viewport = p_viewport, .set_scissor = p_scissor, .set_stencil_ref = p_stencil,
        .set_depth_bounds = real->set_depth_bounds ? p_bounds : NULL,
        .set_depth_bias = real->set_depth_bias ? p_bias : NULL,
        .draw = p_draw, .clear_color = p_clear_color, .clear_depth_stencil = p_clear_depth,
        .present = p_present, .readback = p_readback,
        .depth_readback = real->depth_readback ? p_depth_readback : NULL,
        .color_snapshot = real->color_snapshot ? p_color_snapshot : NULL,
        .texture_upload_ordered = real->texture_upload_ordered,
        .depth_as_color = real->depth_as_color ? p_depth_as_color : NULL,
        .color_subrect = real->color_subrect ? p_color_subrect : NULL,
        .clear_color_rect = real->clear_color_rect ? p_clear_color_rect : NULL,
        .clear_depth_stencil_rect = real->clear_depth_stencil_rect ? p_clear_depth_rect : NULL,
        .color_target_blit = real->color_target_blit ? p_blit : NULL,
        .color_as_rg16f = real->color_as_rg16f ? p_color_as_rg16f : NULL,
        .ignore_unused_mrt_state = real->ignore_unused_mrt_state,
        .try_guest_color_readback = real->try_guest_color_readback ? p_try_readback : NULL,
        .geom_acquire = p_geom_acquire, .draw_geom = p_draw_geom, .geom_fence = p_geom_fence,
        .geom_seq = p_geom_seq, .geom_passed = p_geom_passed,
        .readback_later = p_readback_later,
        .count_begin = real->count_begin ? p_count_begin : NULL, .count_end = real->count_end ? p_count_end : NULL,
        .vs_reads_textures = real->vs_reads_textures,
    };
    A.on = 1;
    fprintf(stderr, "[rsx async] backend thread + %d geometry thread(s)\n", A.workers);
    return &s_proxy;
}

#else
const rsx_draw_backend* rsx_async_wrap(const rsx_draw_backend* real) { return real; }
void rsx_async_flush(void) { }
int rsx_async_active(void) { return 0; }
void* rsx_geom_room_get(u64 bytes, u64* cap) { void* p = malloc((size_t)bytes); *cap = p ? bytes : 0; return p; }
void rsx_geom_room_put(void** p, u64* cap) { free(*p); *p = NULL; *cap = 0; }
#endif
