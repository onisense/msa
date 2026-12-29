/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store. The one other unlocked path is a GETLLAR that re-reserves
 * a marked line (spu_coh_reserve_fast); its ordering argument is there.
 */

#include <stdlib.h>
#include <string.h>
#include "spu_coherency.h"
#include "spu_coh_bitmap.h"

#include <stdint.h>
#include <stdio.h>
#include "ps3emu/log_first.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * exclusion semantics, now shared. MSVC uses a bounded polite spin loop;
 * POSIX spins briefly and then parks on a mutex (see below).
 * ===========================================================================*/
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
static volatile long g_lockline = 0;
static volatile long g_lockline_seq = 0;
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time. */
void spu_lockline_lock(void)
{
    unsigned spins = 0;
    while (_InterlockedExchange(&g_lockline, 1)) {
        do {
            _mm_pause();
            if (++spins >= 4096) { spins = 0; SwitchToThread(); }
        } while (g_lockline);
    }
    _InterlockedIncrement(&g_lockline_seq);   /* odd: a writer is inside */
}
void spu_lockline_unlock(void)
{
    _InterlockedIncrement(&g_lockline_seq);   /* even again */
    _InterlockedExchange(&g_lockline, 0);
}
/* MotorStorm port: a seqlock over the lock-line lock, so the unlocked GETLLAR can tell its
 * 128-byte copy overlapped a writer. The guest inspects that copy before any PUTLLC could
 * fail: libsre's taskset policy halts the SPU on a line whose bitmasks are inconsistent. */
unsigned spu_lockline_seq_begin(void) { return (unsigned)g_lockline_seq; }
int spu_lockline_seq_same(unsigned s)
{
    _ReadWriteBarrier(); _mm_mfence();
    return (unsigned)g_lockline_seq == s;
}
#elif !defined(_WIN32) && (defined(__x86_64__) || defined(__i386__)) && defined(SPU_LOCKLINE_TTAS)
/* MotorStorm port (Linux): the MSVC lock -- test-and-test-and-set with a pause
 * and a yield after a long wait -- and its seqlock, so an unlocked GETLLAR can
 * take the fast path as it does on Windows. With the mutex variant below every
 * GETLLAR went to the locked copy (no seqlock), and five SPU threads spent a
 * fifth of their time on this lock. Opt-in (-DSPU_LOCKLINE_TTAS): not yet shown safe
 * for MotorStorm on Linux (a hang after the intro movie was seen with it on). */
#include <sched.h>
static volatile long g_lockline = 0;
static volatile long g_lockline_seq = 0;
void spu_lockline_lock(void)
{
    unsigned spins = 0;
    while (__atomic_exchange_n(&g_lockline, 1, __ATOMIC_SEQ_CST)) {
        do {
            __builtin_ia32_pause();
            if (++spins >= 4096) { spins = 0; sched_yield(); }
        } while (__atomic_load_n(&g_lockline, __ATOMIC_RELAXED));
    }
    __atomic_add_fetch(&g_lockline_seq, 1, __ATOMIC_SEQ_CST);   /* odd: a writer is inside */
}
void spu_lockline_unlock(void)
{
    __atomic_add_fetch(&g_lockline_seq, 1, __ATOMIC_SEQ_CST);   /* even again */
    __atomic_exchange_n(&g_lockline, 0, __ATOMIC_SEQ_CST);
}
unsigned spu_lockline_seq_begin(void) { return (unsigned)__atomic_load_n(&g_lockline_seq, __ATOMIC_SEQ_CST); }
int spu_lockline_seq_same(unsigned s)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return (unsigned)__atomic_load_n(&g_lockline_seq, __ATOMIC_SEQ_CST) == s;
}
#define SPU_LOCKLINE_HAS_SEQ 1
#elif defined(_WIN32) && !defined(PS3_MINGW)
/* Non-MSVC Windows keeps the plain spin, without a pthread dependency. */
#include <stdatomic.h>
static atomic_flag g_lockline = ATOMIC_FLAG_INIT;
void spu_lockline_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lockline, memory_order_acquire)) { } }
void spu_lockline_unlock(void) { atomic_flag_clear_explicit(&g_lockline, memory_order_release); }
#else
#include <pthread.h>
#include <sched.h>
#include <time.h>
/* Every SPU reservation and every PPU coherent store takes this one lock, so
 * it is acquired very often and held very briefly (a line copy and a short
 * list walk). But its owner is an ordinary host thread: with more guest
 * threads than cores it can be preempted while holding the lock, and a bare
 * test-and-set loop then keeps every waiter spinning on a full core -- the
 * cores the owner needs to run again -- for the rest of its time slice.
 *
 * So: retry for up to 20 us, with exponentially spaced attempts so the
 * waiters do not keep pulling the lock's cache line away from its owner, and
 * then park on the mutex. A running owner releases well inside the spin; a
 * preempted one no longer costs the waiters their cores. The mutex keeps the
 * same non-recursive exclusion and acquire/release publication. */
static pthread_mutex_t g_lockline = PTHREAD_MUTEX_INITIALIZER;
static inline uint64_t spu_lockline_now_ns(void)
{
#if defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}
static inline void spu_lockline_relax(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
/* SPU_LOCKLINE_PROF=1: every 5 s, who took the lock how often, how often it was busy and for how long. */
static int s_lockprof = -1;
static void spu_lockline_note(void* ra, uint64_t waited)
{
    static struct { void* ra; uint64_t n, busy, ns; } t[64];
    static uint64_t next;
    for (int i = 0; i < 64; i++) {
        void* was = __atomic_load_n(&t[i].ra, __ATOMIC_ACQUIRE);
        if (!was && !__atomic_compare_exchange_n(&t[i].ra, &was, ra, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && was != ra) continue;
        if (was && was != ra) continue;
        __atomic_add_fetch(&t[i].n, 1, __ATOMIC_RELAXED);
        if (waited) { __atomic_add_fetch(&t[i].busy, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&t[i].ns, waited, __ATOMIC_RELAXED); }
        break;
    }
    static uint32_t calls;
    if (__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) & 0xfffu) return;
    const uint64_t now = spu_lockline_now_ns(); uint64_t due = __atomic_load_n(&next, __ATOMIC_RELAXED);
    if (now < due || !__atomic_compare_exchange_n(&next, &due, now + 5000000000ull, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
#ifdef PS3_MINGW
#define __executable_start __ImageBase
#endif
    extern char __executable_start;
    for (int i = 0; i < 64 && t[i].ra; i++) {
        const uint64_t n = __atomic_exchange_n(&t[i].n, 0, __ATOMIC_RELAXED), b = __atomic_exchange_n(&t[i].busy, 0, __ATOMIC_RELAXED), w = __atomic_exchange_n(&t[i].ns, 0, __ATOMIC_RELAXED);
        if (n > 500) fprintf(stderr, "[lockprof] 0x%lx: %.0f/s, busy %.0f%%, waits %.1f%% of a core\n", (unsigned long)((char*)t[i].ra - &__executable_start), n / 5.0, 100.0 * b / n, w / 5e7);
    }
}
static inline __attribute__((always_inline)) void spu_lockline_take(void* who)
{
    if (__builtin_expect(s_lockprof, 0)) {
        if (s_lockprof < 0) s_lockprof = getenv("SPU_LOCKLINE_PROF") ? 1 : 0;
        if (s_lockprof) {
            if (!pthread_mutex_trylock(&g_lockline)) { spu_lockline_note(who, 0); return; }
            const uint64_t t0 = spu_lockline_now_ns();
            while (pthread_mutex_trylock(&g_lockline)) { spu_lockline_relax(); if (spu_lockline_now_ns() - t0 > 20000u) { pthread_mutex_lock(&g_lockline); break; } }
            spu_lockline_note(who, spu_lockline_now_ns() - t0);
            return;
        }
    }
    if (!pthread_mutex_trylock(&g_lockline)) return;
    /* MotorStorm port: SPU_LOCKLINE_SPIN_NS sets how long a waiter spins
     * before it parks on the mutex (default 20000). */
    static long long spin_ns = -1;
    if (spin_ns < 0) { const char* e = getenv("SPU_LOCKLINE_SPIN_NS"); spin_ns = e ? atoll(e) : 20000; }
    const uint64_t give_up = spu_lockline_now_ns() + (uint64_t)spin_ns;
    /* x86's pause takes ~140 cycles since Skylake and the lock is held for some
     * 50-100 ns: starting at 16 of them slept a microsecond past every release. */
#if defined(__x86_64__) || defined(__i386__)
    enum { SPIN_FIRST = 1, SPIN_CAP = 32 };
#else
    enum { SPIN_FIRST = 16, SPIN_CAP = 1024 };
#endif
    for (unsigned backoff = SPIN_FIRST;; backoff = backoff < SPIN_CAP ? backoff * 2u : backoff) {
        for (unsigned i = 0; i < backoff; ++i) spu_lockline_relax();
        if (!pthread_mutex_trylock(&g_lockline)) return;
        if (spu_lockline_now_ns() >= give_up) break;
    }
    if (pthread_mutex_lock(&g_lockline)) abort();
}
/* Who takes the lock writes guest lines as it likes, and a GETLLAR that holds only the line's own lock
 * (spu_coh_getllar) must not see half of it: the count is odd while such a holder is inside. The quiet
 * kind is for those who write a line only under its line lock, or with one store. */
static unsigned g_lockline_seq;
/* The light section: a commit to one line -- PUTLLC, a stwcx. or a store to a reserved line -- with the walk
 * over the reservation holders after it. Such commits exclude each other by the line's own lock, so they do
 * not take the global one; they only must not run while somebody holds it loudly, to change a guest line in
 * several steps or to unlink a holder. Each says it is inside in a slot of its own and then looks at the
 * count; a loud locker makes the count odd and then waits for every slot to empty (the store-buffering
 * argument again: one of the two sees the other). With 200 000 PUTLLCs a second the global lock was busy
 * half the time and the game's main thread waited in the same queue. SPU_COH_LIGHT=0 goes back to that. */
#define SPU_LIGHT_SLOTS 64u
static struct { _Alignas(64) unsigned in; } s_light[SPU_LIGHT_SLOTS];
int spu_coh_enter(void)
{
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) { const char* e = getenv("SPU_COH_LIGHT"); on = !(e && e[0] == '0'); }
    if (!on || (__atomic_load_n(&g_lockline_seq, __ATOMIC_RELAXED) & 1u)) return -1;
    static __thread unsigned t_mine;
    if (__builtin_expect(!t_mine, 0)) { static unsigned next; t_mine = 1u + __atomic_fetch_add(&next, 1u, __ATOMIC_RELAXED) % SPU_LIGHT_SLOTS; }
    const unsigned i = t_mine - 1u; unsigned none = 0;
    if (!__atomic_compare_exchange_n(&s_light[i].in, &none, 1u, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return -1;  /* shared slot, taken */
    if (__atomic_load_n(&g_lockline_seq, __ATOMIC_SEQ_CST) & 1u) { __atomic_store_n(&s_light[i].in, 0u, __ATOMIC_RELEASE); return -1; }
    return (int)i;
}
void spu_coh_leave(int slot) { __atomic_store_n(&s_light[slot].in, 0u, __ATOMIC_RELEASE); }
void spu_lockline_lock(void)
{
    spu_lockline_take(__builtin_return_address(0));
    __atomic_exchange_n(&g_lockline_seq, g_lockline_seq + 1u, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < SPU_LIGHT_SLOTS; i++)
        for (unsigned n = 0; __atomic_load_n(&s_light[i].in, __ATOMIC_ACQUIRE);)
            if (++n < 200u) spu_lockline_relax(); else { n = 0; sched_yield(); }
}
void spu_lockline_lock_quiet(void) { spu_lockline_take(__builtin_return_address(0)); }
void spu_lockline_unlock(void)
{
    const unsigned q = __atomic_load_n(&g_lockline_seq, __ATOMIC_RELAXED);
    if (q & 1u) __atomic_store_n(&g_lockline_seq, q + 1u, __ATOMIC_RELEASE);
    if (pthread_mutex_unlock(&g_lockline)) abort();
}
#define SPU_LOCKLINE_POSIX 1
#endif
#if !defined(SPU_LOCKLINE_POSIX)
void spu_lockline_lock_quiet(void) { spu_lockline_lock(); }
int spu_coh_enter(void) { return -1; }
void spu_coh_leave(int slot) { (void)slot; }
#endif
#if !defined(_MSC_VER) && !defined(SPU_LOCKLINE_HAS_SEQ)
/* No seqlock on these paths: an odd value sends every GETLLAR to the locked copy. */
unsigned spu_lockline_seq_begin(void) { return 1u; }
int spu_lockline_seq_same(unsigned s) { (void)s; return 0; }
#endif

#if defined(_WIN32)
#include <windows.h>
static inline void spu_coh_yield(void) { SwitchToThread(); }
static inline void spu_coh_relax(void) { YieldProcessor(); }
#else
#include <sched.h>
static inline void spu_coh_yield(void) { sched_yield(); }
static inline void spu_coh_relax(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
#endif

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

/* Lifted PPU code built with PPU_FAST_STORES reads it by this name (ppu_recomp.h) -- or, where the program puts it
 * at an address of its own (PPU_COH_AT, see there), at that address: port/main.cpp maps it before anything runs. */
#ifdef PPU_COH_AT
#define g_spu_coh_map ((unsigned char*)(PPU_COH_AT))
#else
unsigned char g_spu_coh_map[SPU_COH_BITMAP_SZ];
#endif
#define s_coh_bitmap g_spu_coh_map

/* g_spu_coh_bits (spu_coh_bitmap.h) stays NULL until the first GETLLAR
 * anywhere. That keeps the PPU fast path off the bitmap entirely for a title
 * that runs no SPU code, and keeps every existing test that stores through
 * vm_write* paying one compare against a hot global. Written under the lock;
 * read unlocked, where a stale NULL costs at most one missed event on the very
 * first reservation of the run. */

/* Every live virtual context may retain a reservation between scheduling
 * quanta; physical SPU count is not a bound on this set. All access is under
 * the lock-line lock. Nodes are removed before their context's lifetime ends. */
typedef struct spu_coh_entry {
    spu_context* ctx;
    struct spu_coh_entry* next;
    int slot;                      /* index in s_coh_slots, -1 = none was free */
} spu_coh_entry;
static spu_coh_entry* s_coh_ctxs;
static spu_coh_watch* s_coh_watches;

/* ===========================================================================
 * Who holds what, in one place (MotorStorm port)
 *
 * A notifier used to read resv_valid/resv_ea out of every registered context.
 * Those sit beside fields the SPU thread writes on every channel access, so
 * each PPU store to a marked line pulled a hot cache line out of every SPU
 * core -- 600k times a second in a MotorStorm race, nearly always to find
 * that nobody held the line.
 *
 * A registered context owns a slot: the line it last reserved, bit 0 set, or 0.
 * A slot covers its context's reservation (resv_valid implies the slot names
 * resv_ea's line) but may outlive it: another agent that ends a reservation
 * leaves the slot to its owner. So a slot that does not match proves there is
 * nothing to notify, and one that does means "look at the context".
 *
 * Stores without the lock-line lock. A marked line is usually stale: nobody
 * holds it, nobody watches it. For that case
 *
 *   store (spu_coh_store, spu_coh_try_put)   GETLLAR
 *     line lock (an xchg: full fence)          slot = line (xchg: full fence)
 *     any holder? -> unlock, slow path         read the line
 *     store
 *     full fence
 *     any holder? -> notify under the lock   PUTLLC commit
 *     line unlock                              line lock; compare; copy; unlock
 *
 * A reservation taken before the store is seen by the first or the second look
 * and ends with SPU_EVENT_LR; one the second look misses was published after
 * our fence, so its GETLLAR read our data (the store-buffering argument of
 * spu_coh_reserve_fast). A PUTLLC cannot be between its compare and its copy
 * while we store: that is what the line lock is for. The lost-reservation event
 * may be spurious, as before. Watches (spu_coh_watch_add) are the same as
 * reservations, counted per hash of their line.
 * ===========================================================================*/
#define SPU_COH_SLOTS 32
#define SPU_COH_HASH  256
static struct { _Alignas(64) uint32_t line; } s_coh_slots[SPU_COH_SLOTS];
static _Alignas(64) spu_context* s_coh_slot_ctx[SPU_COH_SLOTS];      /* whose slot: hardly ever changes */
static int s_coh_slot_n;                 /* slots ever used: how far to look */
static int s_coh_slot_overflow;          /* a holder without a slot: always take the lock */
static struct { _Alignas(64) uint32_t v; } s_coh_line_locks[SPU_COH_HASH];
static uint32_t s_coh_watch_n[SPU_COH_HASH];
static inline unsigned spu_coh_hash(uint32_t ea) { return ((ea >> 7) ^ (ea >> 15)) & (SPU_COH_HASH - 1u); }
/* How many slots name a line of this hash. The slots change all the time and lie on a cache line each:
 * walking them three times per store cost ~150 ns, 5-7% of the game's main thread. Zero here, the usual
 * case, says the same with one line that hardly ever changes. The slot is written before its count goes
 * up and after it is cleared the count goes down, so a count seen is a slot seen. */
static struct { _Alignas(64) uint32_t n; } s_coh_held[SPU_COH_HASH];
static inline void spu_coh_slot_set(int slot, uint32_t v)
{
    if (__atomic_load_n(&s_coh_slots[slot].line, __ATOMIC_RELAXED) == v) return;
    const uint32_t old = __atomic_exchange_n(&s_coh_slots[slot].line, v, __ATOMIC_SEQ_CST);
    if (v)   __atomic_add_fetch(&s_coh_held[spu_coh_hash(v)].n, 1u, __ATOMIC_SEQ_CST);   /* full fence */
    if (old) __atomic_sub_fetch(&s_coh_held[spu_coh_hash(old)].n, 1u, __ATOMIC_SEQ_CST);
}

static void spu_coh_slot_take(spu_coh_entry* entry)
{
    entry->slot = -1;
    for (int i = 0; i < SPU_COH_SLOTS; i++) {
        int used = 0;
        for (spu_coh_entry* e = s_coh_ctxs; e && !used; e = e->next)
            used = e != entry && e->slot == i;
        if (used) continue;
        entry->slot = i;
        spu_coh_slot_set(i, 0u);
        __atomic_store_n(&s_coh_slot_ctx[i], entry->ctx, __ATOMIC_RELEASE);     /* before the slot names a line */
        if (i >= s_coh_slot_n) __atomic_store_n(&s_coh_slot_n, i + 1, __ATOMIC_SEQ_CST);
        return;
    }
    __atomic_store_n(&s_coh_slot_overflow, 1, __ATOMIC_SEQ_CST);
}
static void spu_coh_slot_drop(spu_coh_entry* entry)
{
    if (entry->slot >= 0) spu_coh_slot_set(entry->slot, 0u);
}
static inline void spu_coh_slot_publish(int slot, uint32_t ea)
{
    if (slot < 0 || slot >= SPU_COH_SLOTS) return;
    /* Already there: it was published by a full fence before this read too. */
    spu_coh_slot_set(slot, (ea & ~127u) | 1u);
}
/* Might anyone but the context in `skip` care about a write to this line? */
static inline int spu_coh_wanted(uint32_t line, int skip)
{
    const uint32_t v = line | 1u;
    if (__atomic_load_n(&s_coh_slot_overflow, __ATOMIC_RELAXED) ||
        __atomic_load_n(&s_coh_watch_n[spu_coh_hash(line)], __ATOMIC_RELAXED)) return 1;
    if (!__atomic_load_n(&s_coh_held[spu_coh_hash(line)].n, __ATOMIC_ACQUIRE)) return 0;
    const int n = __atomic_load_n(&s_coh_slot_n, __ATOMIC_RELAXED);
    for (int i = 0; i < n; i++)
        if (__atomic_load_n(&s_coh_slots[i].line, __ATOMIC_RELAXED) == v && i != skip) return 1;
    return 0;
}
/* After the store and its fence: does a context other than `self` name this line in its slot? (MotorStorm port)
 * The notifiers walked the list of contexts for it, a cache line each that other cores write next to: 2 % of the
 * whole program. The count per hash answers for nearly every store, by the argument above spu_coh_slot_set. */
static inline int spu_coh_named(uint32_t line, const void* self)
{
    if (__atomic_load_n(&s_coh_slot_overflow, __ATOMIC_RELAXED)) return 1;
    const uint32_t held = __atomic_load_n(&s_coh_held[spu_coh_hash(line)].n, __ATOMIC_ACQUIRE), v = line | 1u;
    if (!held) return 0;
    const int own = self ? __atomic_load_n(&((const spu_context*)self)->coh_listed, __ATOMIC_RELAXED) - 1 : -1;
    if (held == 1u && own >= 0 && own < SPU_COH_SLOTS && __atomic_load_n(&s_coh_slots[own].line, __ATOMIC_RELAXED) == v) return 0;
    const int n = __atomic_load_n(&s_coh_slot_n, __ATOMIC_RELAXED);
    for (int i = 0; i < n; i++)
        if (i != own && __atomic_load_n(&s_coh_slots[i].line, __ATOMIC_RELAXED) == v) return 1;
    return 0;
}
int spu_coh_store_probe(uint32_t ea) { return spu_coh_wanted(ea & ~127u, -1); }
void spu_coh_line_lock(uint32_t ea)
{
    uint32_t* l = &s_coh_line_locks[spu_coh_hash(ea)].v;
    unsigned spins = 0;
    while (__atomic_exchange_n(l, 1u, __ATOMIC_SEQ_CST)) {
        do {
            spu_coh_relax();
            if (++spins >= 256) { spins = 0; spu_coh_yield(); }
        } while (__atomic_load_n(l, __ATOMIC_RELAXED));
    }
}
void spu_coh_line_unlock(uint32_t ea)
{
    __atomic_store_n(&s_coh_line_locks[spu_coh_hash(ea)].v, 0u, __ATOMIC_RELEASE);
}
void spu_coh_release(spu_context* ctx)
{
    const int slot = ctx->coh_listed - 1;
    if (slot >= 0 && slot < SPU_COH_SLOTS) spu_coh_slot_set(slot, 0u);
}

unsigned long g_spu_lr_raise = 0;

/* ===========================================================================
 * Taking a mark off again (MotorStorm port)
 *
 * MotorStorm's main thread rewrites a few hundred KB of per-frame memory every frame, and among the things it
 * builds there are counters that jobs on the SPUs change atomically, now here, now there. After a minute nearly
 * every line of it had been reserved once: 37 000 stores a frame took the line lock and a fence, 1-1.5 ms of the
 * main thread. So a store that comes by the unheld path takes the mark off if
 *   - nobody has reserved the line for 25-50 ms (s_coh_age: the time of the last GETLLAR in units of 2^26 cycles,
 *     one byte a line; every 6 s a line looks young again for a moment, which only puts it off),
 *   - nobody holds or watches it now.
 * Holding the line and its mark: the reader publishes its slot (full fence), then looks whether the mark is
 * still there and puts it back; we take the mark off (full fence), then look for a slot and put it back.
 * One of the two sees the other.
 * What is left is the race of any line's first reservation: a plain store that tested the mark just before it
 * came back is on its way without telling anybody. It is not lost, a PUTLLC writes only the words it changed
 * (spu_coh_commit_line); it either shows in the PUTLLC's compare or counts as made after it; and an SPU that
 * sleeps on the line looks at it again by itself (spu_wait_lr).
 * A PPU's own reservation (lwarx) is not affected: its store-conditional looks at the mark under the line lock,
 * as we do, and again after it; whatever an SPU commits later goes through a new GETLLAR, which puts the mark back
 * first and then breaks PPU reservations as before (their bits in ppu_loader.cpp stay).
 * SPU_COH_UNMARK=0 keeps marks for good, =2 counts, =3 is for the test: no waiting.
 * ===========================================================================*/
#if defined(__x86_64__) && defined(SPU_LOCKLINE_POSIX)
static unsigned char s_coh_age[SPU_COH_LINES];       /* touched pages only: one for 512 KB of guest memory */
static int s_coh_unmark = -1;
static unsigned long s_unmark_n;
static inline unsigned char spu_coh_now(void) { return (unsigned char)(__builtin_ia32_rdtsc() >> 26); }
static __attribute__((noinline, cold)) int spu_coh_unmark_init(void)
{
    const char* e = getenv("SPU_COH_UNMARK"); return s_coh_unmark = e && *e ? (atoi(e) > 0 ? atoi(e) : 0) : 1;
}
static inline int spu_coh_unmarks(void) { const int on = s_coh_unmark; return __builtin_expect(on < 0, 0) ? spu_coh_unmark_init() : on; }
static inline void spu_coh_age_touch(uint32_t ea)
{
    if (!spu_coh_unmarks()) return;
    unsigned char* const a = &s_coh_age[ea >> SPU_COH_LINE_SHIFT]; const unsigned char now = spu_coh_now();
    if (__atomic_load_n(a, __ATOMIC_RELAXED) != now) __atomic_store_n(a, now, __ATOMIC_RELAXED);
}
static inline void spu_coh_mark_set(uint32_t line)
{
    __atomic_fetch_or(&s_coh_bitmap[line >> 3], (unsigned char)(1u << (line & 7)), __ATOMIC_SEQ_CST);
}
/* With the line lock held. */
static void spu_coh_unmark(uint32_t ea)
{
    const uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    if (!spu_coh_unmarks()) return;
    if (s_coh_unmark != 3 && (unsigned char)(spu_coh_now() - __atomic_load_n(&s_coh_age[line], __ATOMIC_RELAXED)) < 2) return;
    if (ea < 0x10000u || ea >= 0xE0000000u) return;
    if (spu_coh_wanted(ea & ~127u, -1)) return;
    __atomic_fetch_and(&s_coh_bitmap[line >> 3], (unsigned char)~(1u << (line & 7)), __ATOMIC_SEQ_CST);
    if (spu_coh_wanted(ea & ~127u, -1)) { spu_coh_mark_set(line); return; }
    if (s_coh_unmark == 2) {
        const unsigned long n = __atomic_add_fetch(&s_unmark_n, 1, __ATOMIC_RELAXED);
        if (!(n & (n - 1)) || !(n & 0xFFF)) fprintf(stderr, "[spu-coh] %lu lines unmarked (now %08X)\n", n, ea & ~127u);
    }
}
/* After the slot is published: is the mark still there? Asked again with the line lock held (GETLLAR's copy)
 * the answer is final: an unmarking before us is over, one after us sees the slot at its first look. */
void spu_coh_mark_keep(uint32_t ea)
{
    const uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    if (__builtin_expect(!(__atomic_load_n(&s_coh_bitmap[line >> 3], __ATOMIC_SEQ_CST) >> (line & 7) & 1), 0)) spu_coh_mark_set(line);
}
#else
static inline void spu_coh_age_touch(uint32_t ea) { (void)ea; }
static inline void spu_coh_mark_set(uint32_t line) { s_coh_bitmap[line >> 3] |= (unsigned char)(1u << (line & 7)); }
static inline void spu_coh_unmark(uint32_t ea) { (void)ea; }
void spu_coh_mark_keep(uint32_t ea) { (void)ea; }
#endif

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    /* Read before writing. The kernel reserves the same few lines over and
     * over, and a store of the same value still takes the cache line away
     * from every other core: each PPU store then missed on the pointer and on
     * the bitmap byte. */
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    const unsigned char bit = (unsigned char)(1u << (line & 7));
    spu_coh_age_touch(ea);          /* before the mark: a mark is never older than its age says */
    if (!(s_coh_bitmap[line >> 3] & bit)) spu_coh_mark_set(line);
    if (!g_spu_coh_bits)
        g_spu_coh_bits = s_coh_bitmap;

    if (!ctx) return;
    if (ctx->coh_listed) { spu_coh_slot_publish(ctx->coh_listed - 1, ea); spu_coh_mark_keep(ea); return; }
    /* coh_listed is clear on a context that was reset while listed. It is
     * slot + 1, or SPU_COH_SLOTS + 1 for a context that got none. */
    spu_coh_entry* entry = s_coh_ctxs;
    while (entry && entry->ctx != ctx) entry = entry->next;
    if (!entry) {
        entry = (spu_coh_entry*)calloc(1, sizeof(*entry));
        if (!entry) {
            fprintf(stderr, "[spu-coh] cannot register reservation holder %p\n", (void*)ctx);
            fflush(stderr);
            abort(); /* A missed holder loses invalidation events, including ABA. */
        }
        entry->ctx = ctx;
        spu_coh_slot_take(entry);
        entry->next = s_coh_ctxs;
        __atomic_store_n(&s_coh_ctxs, entry, __ATOMIC_RELEASE);     /* a commit may be walking the list */
    }
    __atomic_store_n(&ctx->coh_listed, entry->slot >= 0 ? entry->slot + 1 : SPU_COH_SLOTS + 1, __ATOMIC_RELAXED);
    spu_coh_slot_publish(entry->slot, ea);
    spu_coh_mark_keep(ea);
}

void spu_coh_watch_add(spu_coh_watch* watch, uint32_t ea,
                       void (*wake)(void*), void* opaque)
{
    /* Arming the existing bitmap makes PPU stores/CAS and MFC writes use
     * the same serialized commit/notify path as SPU reservations. */
    spu_coh_reserve(NULL, ea);
    watch->line = ea & ~127u;
    watch->wake = wake;
    watch->opaque = opaque;
    watch->next = s_coh_watches;
    s_coh_watches = watch;
    __atomic_add_fetch(&s_coh_watch_n[spu_coh_hash(watch->line)], 1u, __ATOMIC_SEQ_CST);
    spu_coh_mark_keep(ea);
}

void spu_coh_watch_remove(spu_coh_watch* watch)
{
    for (spu_coh_watch** link = &s_coh_watches; *link; link = &(*link)->next) {
        if (*link != watch) continue;
        *link = watch->next;
        watch->next = NULL;
        __atomic_sub_fetch(&s_coh_watch_n[spu_coh_hash(watch->line)], 1u, __ATOMIC_SEQ_CST);
        return;
    }
}

static void spu_coh_wake_watches(uint32_t line)
{
    for (spu_coh_watch* w = s_coh_watches; w; w = w->next)
        if (w->line == line) w->wake(w->opaque);
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before removal would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        spu_coh_entry* entry = *link;
        *link = entry->next;
        spu_coh_slot_drop(entry);
        free(entry);
        break;
    }
    __atomic_store_n(&ctx->coh_listed, 0, __ATOMIC_RELAXED);
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link;) {
        spu_coh_entry* entry = *link;
        uintptr_t c = (uintptr_t)entry->ctx;
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, entry->ctx->image_id);
            *link = entry->next;
            spu_coh_slot_drop(entry);
            free(entry);
        } else {
            link = &entry->next;
        }
    }
    spu_lockline_unlock();
}

/* For port/peek.cpp: every registered context, and what the marks say about the line it holds. */
void spu_coh_each(void (*f)(const spu_context* c, uint32_t slot, void* o), void* o)
{
    for (spu_coh_entry* e = s_coh_ctxs; e; e = e->next) f(e->ctx, e->slot >= 0 ? s_coh_slots[e->slot].line : 0u, o);
}
int spu_coh_is_reserved(uint32_t addr)
{
    return spu_coh_line_reserved(addr);
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
/* ppu_loader.cpp, when linked. The loader is compiled per game, so the host,
 * the fixtures and any build without it have no PPU reservations to break.
 * POSIX: a weak no-op definition the loader's overrides (a weak undefined
 * reference is not enough: ld64 only lets those stay unresolved for dylib
 * symbols). link.exe/lld-link: the linker's own default (see ppu_gcm_pump in
 * ppu_loader.cpp). */
#if defined(_MSC_VER)
void ppu_resv_break_line(uint32_t ea);
void ppu_resv_break_line_absent(uint32_t ea) { (void)ea; }
#pragma comment(linker, "/alternatename:ppu_resv_break_line=ppu_resv_break_line_absent")
#else
__attribute__((weak)) void ppu_resv_break_line(uint32_t ea) { (void)ea; }
#endif

/* ===========================================================================
 * GETLLAR without the lock-line lock
 *
 * Every SPURS policy module polls its workload lines with GETLLAR, so taking
 * the one global lock for each poll serialized every SPU on a 128-byte copy.
 * A poll is almost always a context that already holds a node in s_coh_ctxs
 * re-reading a line that is already marked, and for that case the lock buys
 * nothing the reservation itself does not:
 *
 *   reader (spu_coh_reserve_fast + caller)    writer (any notifier caller)
 *     resv_valid = 0, resv_ea = ea,             store the new line data
 *     resv_valid = 1                            spu_coh_writer_fence()
 *     seq_cst fence                             load resv_valid / resv_ea
 *     copy the line                             if they cover the line:
 *                                                 LR, resv_valid = 0
 *
 * This is the store-buffering (Dekker) shape: with a seq_cst fence between the
 * store and the load on both sides, the two fences are ordered, so at least
 * one side sees the other. Either the reader's copy already holds the write
 * (an ordinary GETLLAR after the store), or the writer sees the reservation
 * and ends it -- the reader may then hold a stale or torn copy, but its
 * PUTLLC fails and it has SPU_EVENT_LR, exactly as for a write landing just
 * after a locked GETLLAR. A writer that loads stale resv_valid/resv_ea is one
 * whose fence came first, so the copy already holds its data; at worst it
 * ends the new reservation spuriously. What the reader gives up is a copy
 * atomic against a writer's multi-store critical section, but such a copy is
 * always followed by that writer's notify, so the reservation is ended.
 *
 * Two preconditions keep every writer of the line on that right-hand side:
 *  - the line is already marked. Marks are never cleared, so every store path
 *    that checks spu_coh_is_reserved takes the notifier for this line.
 *  - ctx is already in s_coh_ctxs (coh_listed). The node was linked under the
 *    lock by an earlier GETLLAR of this same thread, so any writer whose
 *    critical section could overlap this read walks past it.
 * Anything else takes the lock and spu_coh_reserve as before.
 *
 * Writers still hold the lock-line lock, so they stay serialized with each
 * other and with PUTLLC's compare-and-commit; only the reader stopped
 * waiting. resv_valid and resv_ea are accessed atomically on both sides of
 * the race; everything else about a reservation is still only touched by the
 * owning thread or under the lock.
 * ===========================================================================*/
static inline void spu_coh_writer_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

/* Whoever waits for the line's lock with a stwcx. must find its reservation gone, not learn of it a moment later: the lock is
 * his at once, and what he stores was worked out from words read partly before this write and partly after it (2 of 2.4
 * million in tools/test_line_atomics.py; cellSpursSendSignal then answers "no such task" and the signal is lost). The SPUs
 * that hold the line are told by the notify that follows every such write. */
void spu_coh_line_unlock_written(uint32_t ea)
{
    spu_coh_writer_fence();
    ppu_resv_break_line(ea);
    spu_coh_line_unlock(ea);
}

static inline int spu_coh_holds(const spu_context* c, uint32_t line)
{
    return __atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED) &&
           (__atomic_load_n(&c->resv_ea, __ATOMIC_RELAXED) & ~127u) == line;
}

int spu_coh_reserve_fast(spu_context* ctx, uint32_t ea)
{
    if (!ctx || !__atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED) ||
        !spu_coh_is_reserved(ea))
        return 0;
    /* Retire any older reservation before retargeting it. The fence is what
     * the argument above rests on. */
    __atomic_store_n(&ctx->resv_valid, 0, __ATOMIC_RELAXED);
    spu_coh_age_touch(ea);
    spu_coh_slot_publish(ctx->coh_listed - 1, ea);
    spu_coh_mark_keep(ea);         /* spu_coh_unmark: the mark tested above may be gone */
    __atomic_store_n(&ctx->resv_ea, ea, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_valid, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 1;
}

/* The reservation of `c` on this line is lost, if it has one. */
static inline void spu_coh_take_away(spu_context* c, uint32_t line, int why)
{
    if (!spu_coh_holds(c, line)) return;
    SPU_EVENT_SET(c, SPU_EVENT_LR);
    __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);   /* reservation lost, PUTLLC must fail */
    /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
     * always fails for "no reservation" is useless without knowing who
     * took it away -- a peer SPU, or the PPU committing to the line. */
    if (why) { static int s_w = -1;
      if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
      if (s_w) { static unsigned long long n;
          if ((++n % 200000) == 1)
              fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                      n, line, c->image_id, (void*)c); } }
    g_spu_lr_raise++;
    /* The event_status store has to be visible before the wake. The
     * waiter re-polls its predicate on a timeout as well, so a
     * straggling store costs latency and not the wakeup itself. */
    spu_ch_wake(c);
}
static inline void spu_coh_tell(uint32_t line, const void* self, int why)
{
    if (!spu_coh_named(line, self)) return;
    if (!__atomic_load_n(&s_coh_slot_overflow, __ATOMIC_RELAXED)) {     /* every holder has a slot: the slots say who */
        const int n = __atomic_load_n(&s_coh_slot_n, __ATOMIC_RELAXED);
        for (int i = 0; i < n; i++) {
            if (__atomic_load_n(&s_coh_slots[i].line, __ATOMIC_ACQUIRE) != (line | 1u)) continue;
            spu_context* c = __atomic_load_n(&s_coh_slot_ctx[i], __ATOMIC_RELAXED);
            if (c && (const void*)c != self) spu_coh_take_away(c, line, why);
        }
        return;
    }
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next) {
        if (entry->slot >= 0 &&
            __atomic_load_n(&s_coh_slots[entry->slot].line, __ATOMIC_RELAXED) != (line | 1u)) continue;
        spu_context* c = entry->ctx;
        if (c && (const void*)c != self) spu_coh_take_away(c, line, why);
    }
}
void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t line = ea & ~127u;
    spu_coh_writer_fence();        /* the store before every look below */
    ppu_resv_break_line(ea);
    if (__atomic_load_n(&s_coh_watch_n[spu_coh_hash(line)], __ATOMIC_RELAXED)) spu_coh_wake_watches(line);
    spu_coh_tell(line, self, 0);
}

void spu_coh_notify_write(uint32_t ea)
{
    uint32_t line = ea & ~127u;
    spu_coh_writer_fence();        /* the store before every look below */
    ppu_resv_break_line(ea);
    if (__atomic_load_n(&s_coh_watch_n[spu_coh_hash(line)], __ATOMIC_RELAXED)) spu_coh_wake_watches(line);
    spu_coh_tell(line, NULL, 1);
}

static inline void spu_coh_put_bytes(void* dst, const void* src, uint32_t n)
{
    /* The guest's word-sized stores stay single stores. */
    switch (n) {
    case 1: { uint8_t v; memcpy(&v, src, 1); __atomic_store_n((uint8_t*)dst, v, __ATOMIC_RELAXED); return; }
    case 2: { uint16_t v; memcpy(&v, src, 2); memcpy(dst, &v, 2); return; }
    case 4: { uint32_t v; memcpy(&v, src, 4); memcpy(dst, &v, 4); return; }
    case 8: { uint64_t v; memcpy(&v, src, 8); memcpy(dst, &v, 8); return; }
    default: memcpy(dst, src, n);
    }
}

/* 0: nothing written, somebody wants the line. 1: written. */
static inline int spu_coh_store_unheld(uint32_t ea, void* dst, const void* src, uint32_t n, const void* self, int skip)
{
    const uint32_t line = ea & ~127u;
    if (spu_coh_wanted(line, skip)) return 0;
    spu_coh_line_lock(ea);
    if (spu_coh_wanted(line, skip)) { spu_coh_line_unlock(ea); return 0; }
    /* a word is stored and fenced at once: one locked instruction on the line instead of a store and a fence that waits for it */
    if (n == 4 && !(ea & 3u)) { uint32_t v; memcpy(&v, src, 4); (void)__atomic_exchange_n((uint32_t*)dst, v, __ATOMIC_SEQ_CST); }
    else { spu_coh_put_bytes(dst, src, n); __atomic_thread_fence(__ATOMIC_SEQ_CST); }
    ppu_resv_break_line(ea);       /* a stwcx. commits under this line lock too, so it sees the break */
    const int late = spu_coh_wanted(line, skip);
    if (!late) spu_coh_unmark(ea);
    spu_coh_line_unlock(ea);
    if (late) {
        const int in = spu_coh_enter();
        if (in < 0) spu_lockline_lock_quiet();
        spu_coh_notify_write_except(ea, self);
        if (in < 0) spu_lockline_unlock(); else spu_coh_leave(in);
    }
    return 1;
}

/* GETLLAR with the line lock alone, for a registered context on a marked line: every poll of a SPURS
 * kernel. The reservation is published (full fence) before the line is read, and whoever writes the line
 * looks for holders after its write, so a write is either in the copy or ends the reservation; the line
 * lock keeps the copy whole against writers of more than one word. 0: not this case, nothing done. */
int spu_coh_getllar(spu_context* ctx, uint32_t ea, void* ls, const void* mem)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("SPU_LLAR_LINE"); on = !(e && e[0] == '0'); }
    if (!on) return 0;
#ifdef SPU_LOCKLINE_POSIX
    const unsigned q = __atomic_load_n(&g_lockline_seq, __ATOMIC_ACQUIRE);
    if ((q & 1u) || !spu_coh_reserve_fast(ctx, ea)) return 0;
    spu_coh_line_lock(ea);
    spu_coh_mark_keep(ea);
    memcpy(ls, mem, 128);
    spu_coh_line_unlock(ea);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&g_lockline_seq, __ATOMIC_RELAXED) == q;   /* no: the caller reads it again under the lock */
#else
    return 0;
#endif
}

void spu_coh_store(uint32_t ea, void* dst, const void* src, uint32_t n)
{
    const int whole = (ea & 127u) + n <= 128u;
#ifdef SPU_COH_STORE_PROF           /* whose lines the PPU's stores keep hitting and why they are marked; printed every 2 M of them */
    {   static struct { uint32_t line; unsigned n; } t[65536]; static unsigned total, why[8];
        const uint32_t l = ea >> 7; const int w = spu_coh_wanted(ea & ~127u, -1) ? 0 : ea >= 0xE0000000u || ea < 0x10000u ? 1 : 0 ? 3 :
            (unsigned char)(spu_coh_now() - s_coh_age[l]) >= 3 ? 5 : ppu_cas_line_seen(ea) ? 2 : 4;
        __atomic_fetch_add(&why[w], 1, __ATOMIC_RELAXED);
        for (unsigned i = l * 2654435761u >> 16, k = 0; k < 64; k++, i = (i + 1) & 65535u) {
            uint32_t z = 0;
            if (t[i].line == (ea | 127u) || (!t[i].line && __atomic_compare_exchange_n(&t[i].line, &z, ea | 127u, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) || z == (ea | 127u)) {
                __atomic_fetch_add(&t[i].n, 1, __ATOMIC_RELAXED); break; } }
        if ((__atomic_add_fetch(&total, 1, __ATOMIC_RELAXED) & 0x1FFFFFu) == 0) {
            unsigned used = 0; for (int i = 0; i < 65536; i++) used += t[i].n != 0;
            fprintf(stderr, "[cohstore] --- %u lines; held %u, fixed range %u, young and with ppu atomics %u, came back %u, young %u, old %u\n", used, why[0], why[1], why[2], why[3], why[4], why[5]);
            memset(why, 0, sizeof why);
            for (int r = 0; r < 40; r++) { int b = 0; for (int i = 1; i < 65536; i++) if (t[i].n > t[b].n) b = i;
                fprintf(stderr, "[cohstore] %08X %u\n", t[b].line & ~127u, t[b].n); t[b].n = 0; }
            for (int i = 0; i < 65536; i++) t[i].n = 0; } }
#endif
    if (whole && spu_coh_store_unheld(ea, dst, src, n, NULL, -1)) return;
    const int in = whole ? spu_coh_enter() : -1;
    if (whole) {                    /* sixteen bytes are two stores: not into the middle of a GETLLAR's copy */
        if (in < 0) spu_lockline_lock_quiet();
        spu_coh_line_lock(ea);
        spu_coh_put_bytes(dst, src, n);
        spu_coh_line_unlock_written(ea);
    } else {
        spu_lockline_lock();
        spu_coh_put_bytes(dst, src, n);
    }
    spu_coh_notify_write(ea);
    if (in < 0) spu_lockline_unlock(); else spu_coh_leave(in);
}

int spu_coh_try_put(const spu_context* ctx, uint32_t ea, void* dst, const void* src, uint32_t n)
{
    return spu_coh_store_unheld(ea, dst, src, n, ctx, ctx ? ctx->coh_listed - 1 : -1);
}

#ifdef __cplusplus
}
#endif
