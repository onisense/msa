/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * An SPU that issues GETLLAR holds a reservation on a 128-byte line and then
 * spins, waiting for someone else to change it. On real hardware a store by
 * ANY other processor to that line kills the reservation and raises
 * SPU_EVENT_LR on the reserving SPU, which is how a parked SPURS idle service
 * learns that the PPU has posted work. Emulated, the two halves live on
 * different host threads with nothing between them, so the SPU half alone gets
 * PUTLLC right (it compares the line before committing) while the PPU half
 * never tells anyone it wrote. The service sleeps through the signal.
 *
 * This is the missing half. Every line an SPU reserves is marked in a bitmap;
 * the PPU store paths (runtime/ppu/ppu_memory.h and runtime/ppu/ppu_loader.cpp)
 * check the bitmap, and on a hit commit the store under the same lock-line lock
 * the SPU's GETLLAR/PUTLLC transaction takes, then notify. That does two things
 * at once: the store can no longer land inside a PUTLLC's compare/commit window
 * (where it would be silently reverted), and the reserving SPU gets its event.
 *
 * The bitmap check is a shift and a load against a global that stays zero until
 * an SPU actually reserves something, so a title that never runs SPU code pays
 * one predictable branch per store.
 */

#ifndef SPU_COHERENCY_H
#define SPU_COHERENCY_H

#include "spu_context.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SPU external event: lock-line reservation lost. */
#define SPU_EVENT_LR  0x400u

/* The lock-line lock. One process-wide spinlock serializing every lock-line
 * transaction, SPU and PPU alike: the SPU's GETLLAR snapshot and PUTLLC
 * compare-and-commit, and a PPU store or stwcx to a line some SPU has
 * reserved. The critical sections are two 128-byte memcpy and a memcmp. */
void spu_lockline_lock(void);
void spu_lockline_lock_quiet(void);
int  spu_coh_enter(void);              /* the light section, spu_coherency.c: a slot, or -1 = take the lock */
void spu_coh_leave(int slot);
void spu_lockline_unlock(void);
/* Odd from begin = a writer is inside; same() = no writer overlapped since begin. */
unsigned spu_lockline_seq_begin(void);
int spu_lockline_seq_same(unsigned s);

/* Mark `ea`'s 128-byte line as SPU-reserved and remember `ctx` as a possible
 * reservation holder. Called from the SPU's GETLLAR with the lock held.
 *
 * By default lines are marked and never unmarked. A line the SPURS kernel
 * reserves is reserved again microseconds later, and a stale mark costs one
 * locked PPU store. SPU_COH_UNMARK=1 takes old marks off (spu_coherency.c). */
void spu_coh_reserve(spu_context* ctx, uint32_t ea);

/* GETLLAR fast path: publish ctx's reservation of ea WITHOUT the lock-line
 * lock, when ctx is already a registered holder and ea's line already marked.
 * Returns 0 when the caller must take the lock and call spu_coh_reserve
 * instead. On 1 the caller copies the line, also without the lock. */
int spu_coh_reserve_fast(spu_context* ctx, uint32_t ea);

/* Is `addr`'s line marked? The PPU store fast path -- a range-free O(1) bitmap
 * lookup guarded by a global that is zero until the first GETLLAR. */
int spu_coh_is_reserved(uint32_t addr);

/* A store by the PPU landed on `ea`'s line. Raise SPU_EVENT_LR on every SPU
 * whose live reservation covers it, drop that reservation, and wake the host
 * thread in case it is parked in `rdch SPU_RdEventStat`.
 *
 * Expects the lock-line lock held, so that the store this is reporting and the
 * reservation state it clears are seen by an SPU's PUTLLC as one transaction. */
void spu_coh_notify_write(uint32_t ea);
/* Remove a context from the reserving set. MUST be called before a
 * transient (stack-allocated) spu_context goes out of scope. */
void spu_coh_unregister(spu_context* ctx);
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi);  /* thread exit */
/* As above, but leaves `self`'s own reservation alone: an SPU's own MFC
 * write does not cost it its reservation on hardware. */
void spu_coh_notify_write_except(uint32_t ea, const void* self);

/* ctx no longer holds the reservation it last published (its PUTLLC consumed
 * it). Called by ctx's own thread, with the lock-line lock held. */
void spu_coh_release(spu_context* ctx);

/* MotorStorm port: a store of n bytes (1, 2, 4 or 8) by the PPU into a line
 * whose mark may be stale. Marks are never cleared, so a title's job data keeps
 * paying for a reservation some SPU held on that line minutes ago: MotorStorm
 * made ~450k such stores a second in a race. When nobody holds the line this
 * commits without the lock-line lock; otherwise it does what the caller did
 * before: lock, store, notify, unlock. The argument is in spu_coherency.c. */
void spu_coh_store(uint32_t ea, void* dst, const void* src, uint32_t n);
int spu_coh_getllar(spu_context* ctx, uint32_t ea, void* ls, const void* mem);
int spu_coh_store_probe(uint32_t ea);   /* would it take the lock now? (tests) */
/* The same for the piece of an SPU's PUT that lies in one marked line. Returns
 * 0, having written nothing, if someone (other than ctx) holds the line and
 * the caller must take the lock-line lock. */
int spu_coh_try_put(const spu_context* ctx, uint32_t ea, void* dst, const void* src, uint32_t n);
/* Keep those two out of one line while its contents are compared and replaced.
 * Inside the lock-line lock; does not nest. */
/* A PUTLLC's commit: the line held `was` when it was compared a moment ago, and `now` goes in. Only the words that
 * differ are written. Whoever stores to a line without the SPU mark takes no lock, and the first GETLLAR of a line
 * can set the mark while such a store is under way: landing between the compare and a copy of all 128 bytes, it was
 * gone, though it had nothing to do with the words the PUTLLC changed (test_spu_coh_commit). */
static inline void spu_coh_commit_line(void* mem, const void* now, const void* was)
{
    const uint32_t* n = (const uint32_t*)now; const uint32_t* w = (const uint32_t*)was;
#if defined(__GNUC__) || defined(__clang__)
    typedef uint32_t __attribute__((may_alias)) u32a;
    for (int i = 0; i < 32; i += 2) {
        const uint32_t a = ((const u32a*)n)[i], b = ((const u32a*)n)[i + 1];
        const int da = a != ((const u32a*)w)[i], db = b != ((const u32a*)w)[i + 1];
        if (da & db) { uint64_t v; __builtin_memcpy(&v, (const char*)now + i * 4, 8); __atomic_store_n((uint64_t __attribute__((may_alias))*)((char*)mem + i * 4), v, __ATOMIC_RELAXED); }
        else if (da) __atomic_store_n((u32a*)mem + i, a, __ATOMIC_RELAXED);
        else if (db) __atomic_store_n((u32a*)mem + i + 1, b, __ATOMIC_RELAXED);
    }
#else
    for (int i = 0; i < 32; i++) if (n[i] != w[i]) ((volatile uint32_t*)mem)[i] = n[i];
#endif
}
void spu_coh_line_lock(uint32_t ea);
void spu_coh_line_unlock(uint32_t ea);
void spu_coh_line_unlock_written(uint32_t ea);   /* ...after a write to the line: breaks the PPU reservations on it first */
void spu_coh_mark_keep(uint32_t ea);   /* a reservation of ea is published, the line lock held: its mark stays (spu_coh_unmark) */

/* Scoped host waiters for real writes to a guest 128-byte line. Add, remove,
 * and callbacks all run under the lock-line lock. A watch remains caller-owned
 * until remove returns; callbacks must not re-enter coherence or alter watches.
 * They may wake a host waiter, but must not manufacture guest state. */
typedef struct spu_coh_watch {
    uint32_t line;
    void (*wake)(void* opaque);
    void* opaque;
    struct spu_coh_watch* next;
} spu_coh_watch;
void spu_coh_watch_add(spu_coh_watch* watch, uint32_t ea,
                       void (*wake)(void*), void* opaque);
void spu_coh_watch_remove(spu_coh_watch* watch);

/* Count of LR events delivered. A parked SPURS service that never wakes with
 * this at zero is a coherence miss; nonzero moves the question downstream. */
extern unsigned long g_spu_lr_raise;

#ifdef __cplusplus
}
#endif

#endif /* SPU_COHERENCY_H */
