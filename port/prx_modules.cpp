/*
 * MotorStorm port: LLE firmware modules -- load the user's own decrypted, lifted PRX.
 *
 * Artifacts per module (local only, never committed; tools/lift_prx_module.sh <name> <base>):
 *   firmware/<name>_out/<name>_image.bin   relocated image (read at run time: no firmware
 *                                           bytes are compiled into the exe)
 *   recompiled_prx/<name>/*.cpp            lifted code, symbols prefixed <name>_
 *   recompiled_prx/<name>/<name>_exports.c NID -> base-0 OPD vaddr
 *
 * Once loaded, ps3_hle_call() (runtime/ppu/ppu_hle.cpp) resolves every NID a module exports
 * to the lifted firmware instead of the HLE stub; cross-module imports go the same way.
 *
 * PS3_LLE=<comma list> overrides which modules load (default: all below); PS3_LLE=none -> HLE only.
 * PS3_LLE_DIR=<dir>    directory holding <name>_out/ (default C:/msa-port/firmware on Windows,
 *                      ./firmware elsewhere; tools/run_port.sh sets it).
 */
#include "prx_loader.h"
#include "ppu_recomp.h"   /* ppu_context (lr) */
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <thread>
#include <chrono>
#include <algorithm>


#define LLE_MODULE_DECL(n)                                                     \
    extern "C" const prx_func_entry n##_function_table[];                     \
    extern "C" const uint64_t       n##_function_table_count;                 \
    extern "C" const prx_export     n##_exports[];                            \
    extern "C" const uint32_t       n##_export_count;
LLE_MODULE_DECL(libsre)
LLE_MODULE_DECL(libfont)
LLE_MODULE_DECL(libfontFT)
LLE_MODULE_DECL(libfreetype)

struct LleModule {
    const char* name;
    uint32_t base, code_start, code_end;          /* code range: firmware/<name>_out/code_range.txt */
    const prx_func_entry* funcs; const uint64_t* func_count;
    const prx_export* exports;   const uint32_t* export_count;
};
#define LLE(n, b, cs, ce) { #n, b, cs, ce, n##_function_table, &n##_function_table_count, n##_exports, &n##_export_count }
static const LleModule kModules[] = {
    LLE(libsre,      0x30000000u, 0x30000000u, 0x3002E000u),   /* SPURS / cellSync */
    LLE(libfont,     0x30100000u, 0x30100000u, 0x3010D860u),   /* cellFont */
    LLE(libfontFT,   0x30200000u, 0x30200000u, 0x30209DDCu),   /* cellFontFT */
    LLE(libfreetype, 0x30300000u, 0x30300000u, 0x3036C7B8u),   /* cell_FreeType2 */
};

static void reg(uint32_t guest, void (*host)(void*))
{
    ppu_register_function(guest, (void (*)(ppu_context*))host);
}

static bool wanted(const char* name)
{
    const char* sel = getenv("PS3_LLE");
    if (!sel || !*sel) return true;
    if (!strcmp(sel, "none")) return false;
    std::string s = std::string(",") + sel + ",";
    return s.find(std::string(",") + name + ",") != std::string::npos;
}

static void load_one(const LleModule& m, const char* dir)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s_out/%s_image.bin", dir, m.name, m.name);
    uint32_t size = 0;
    uint8_t* img = prx_image_load_file(path, &size);
    if (!img) { fprintf(stderr, "[lle] %s: image %s not readable -- staying on HLE\n", m.name, path); return; }

    /* The raw-mode lift can emit spurious entries outside the module (tail-entry wrapper
     * artefacts). Registering them would shadow real game functions, so only the module's
     * own code range goes into the dispatch table. */
    std::vector<prx_func_entry> funcs;
    for (uint64_t i = 0; i < *m.func_count; i++) {
        const prx_func_entry& f = m.funcs[i];
        if (f.addr >= m.code_start && f.addr < m.code_end) funcs.push_back(f);
    }
    prx_module pm = {};
    pm.name = m.name; pm.base = m.base; pm.image = img; pm.image_size = size;
    pm.funcs = funcs.data(); pm.func_count = funcs.size();
    pm.exports = m.exports; pm.export_count = *m.export_count;
    prx_load_result r = prx_load_module(&pm, reg);
    fprintf(stderr, "[lle] %-11s %s: %u/%llu funcs, %u exports, image %u bytes @0x%08X\n",
            m.name, r.ok ? "OK" : "FAILED", r.funcs_registered, (unsigned long long)*m.func_count,
            *m.export_count, size, m.base);
    free(img);   /* prx_load_module copied it into guest RAM */
}

/* ---------------------------------------------------------------------------
 * PS3_ZLIB_CHECK=1: verify edgezlib's output against a host inflate.
 *
 * The title decompresses psarc blocks IN PLACE: the compressed block sits at the tail of
 * a 64 KB output buffer (src + srcSize == dst + 0x10000) and is pushed to the edgezlib
 * task through _cellSpursLFQueuePushBody (element: src, dst, srcSize, dstMax, ...).
 * A wrapper module re-exports that NID (last loaded export wins), snapshots the
 * compressed bytes at push time, and on the next push into the same buffer (the
 * previous request has completed and been consumed by then) inflates the snapshot on
 * the host and compares it with guest memory -- excluding the tail the new compressed
 * block already overwrote.
 * -------------------------------------------------------------------------*/
extern "C" int stbi_zlib_decode_noheader_buffer(char* obuffer, int olen, const char* ibuffer, int ilen);
extern "C" uint32_t vm_read32(uint64_t addr);
extern "C" uint8_t* vm_base;

extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);   /* ppu_recomp: cross-fragment chain */
/* Run a lifted function to completion the way lifted callers do (call + DRAIN_TRAMPOLINE):
 * a lifted body may return with the rest of its work queued as a trampoline. */
static void run_lifted(void (*fn)(void*), void* ctx)
{
    fn(ctx);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(ctx); }
}
static void (*s_push_orig)(void*) = nullptr;
static void (*s_wait_orig)(void*) = nullptr;
static std::mutex s_z_lock;
static uint32_t s_z_seq, s_z_ok, s_z_bad, s_z_undecodable;
/* Queue element (built at 0x0099DC84): +0 src, +4 dst, +8 compressed size, +0xC bytes to keep,
 * +0x10 &slot.busy|1, +0x14 event flag, +0x18 u16 bits, +0x1A u16 skip head, +0x1C u16 skip tail.
 * The fios layer reads a 64K block in 4K windows (skip 0,0x1000,... ) -- edgezlib inflates the
 * whole stream and PUTs only [skip, skip+keep). */
struct ZPending { uint32_t dst = 0, seq = 0, skip = 0, keep = 0; std::vector<uint8_t> src; };
static thread_local ZPending t_z;
struct ctx_view { uint64_t gpr[32]; };   /* ppu_context starts with gpr[32] */

/* The title reads small pieces: for every 4 KB window of a packed 64 KB block the SPU task unpacked the whole block again, up to sixteen
 * times, and the main thread stood waiting for each (saving a vehicle: 1500 of them, 4 s of a frozen picture; every loading screen).
 * A window's block is unpacked here once and kept whole with its packed bytes; the next window of it is a copy. The packed bytes are
 * compared in full, so an answer is never another block's. A request for a whole block goes to the SPU as before.
 * PS3_EZ_CACHE=<blocks> (48), 0: off; PS3_EZ_CACHE_CHECK=1: every kept answer is compared with a fresh unpacking. */
namespace {
struct EzBlock { std::vector<uint8_t> src, out; uint64_t used = 0; };
std::mutex s_ez_lock; std::vector<EzBlock> s_ez; uint64_t s_ez_clock, s_ez_hit, s_ez_miss;
}
static bool ez_window_from_cache(uint32_t el)
{
    static const size_t blocks = getenv("PS3_EZ_CACHE") ? (size_t)atoi(getenv("PS3_EZ_CACHE")) : 48u;
    static const bool check = getenv("PS3_EZ_CACHE_CHECK") != nullptr;
    const uint32_t src = vm_read32(el), dst = vm_read32(el + 4), ssz = vm_read32(el + 8), keep = vm_read32(el + 0xC);
    const uint32_t busy = vm_read32(el + 0x10) & ~3u, skip = vm_read32(el + 0x18) & 0xFFFFu, tail = vm_read32(el + 0x1C) >> 16;
    const uint32_t all = skip + keep + tail;
    if (!blocks || !busy || !src || !dst || ssz < 16 || ssz > 0x10000u || !keep || !(skip | tail) || all > 0x10000u) return false;
    const uint8_t* const in = vm_base + src;
    bool done = false;
    EzBlock n; if (check) n.src.assign(in, in + ssz);       /* the answer is written over the packed bytes: they lie in the same buffer */
    {
        std::lock_guard<std::mutex> g(s_ez_lock);
        for (EzBlock& b : s_ez)
            if (b.src.size() == ssz && b.out.size() == all && !memcmp(b.src.data(), in, ssz)) {
                b.used = ++s_ez_clock; s_ez_hit++;
                memcpy(vm_base + dst, b.out.data() + skip, keep);
                done = true;
                break;
            }
    }
    if (!done || check) {
        if (!check) n.src.assign(in, in + ssz);
        n.out.resize(all);
        if (stbi_zlib_decode_noheader_buffer((char*)n.out.data(), (int)all, (const char*)n.src.data(), (int)ssz) != (int)all) { if (done) fprintf(stderr, "[ez-cache] a kept block does not unpack\n"); return done; }
        if (done) {
            if (memcmp(vm_base + dst, n.out.data() + skip, keep)) fprintf(stderr, "[ez-cache] WRONG window %X+%X of %08X\n", skip, keep, src);
        } else {
            memcpy(vm_base + dst, n.out.data() + skip, keep);
            std::lock_guard<std::mutex> g(s_ez_lock);
            n.used = ++s_ez_clock; s_ez_miss++;
            if (s_ez.size() < blocks) s_ez.push_back(std::move(n));
            else { size_t at = 0; for (size_t i = 1; i < s_ez.size(); i++) if (s_ez[i].used < s_ez[at].used) at = i; s_ez[at] = std::move(n); }
        }
    }
    if (check && !((s_ez_hit + s_ez_miss) % 500)) fprintf(stderr, "[ez-cache] %llu kept, %llu unpacked\n", (unsigned long long)s_ez_hit, (unsigned long long)s_ez_miss);
    __atomic_store_n((uint32_t*)(vm_base + busy), 0u, __ATOMIC_RELEASE);       /* what the task does at its end: func_00E7D1E8 then does not wait */
    return true;
}
static thread_local uint32_t t_ez_last[9];
static void ez_push(void* vctx)
{
    for (int i = 0; i < 8; i++) t_ez_last[i] = vm_read32((uint32_t)((ctx_view*)vctx)->gpr[4] + 4u * i);
    t_ez_last[8] = (uint32_t)((ppu_context*)vctx)->lr;
    if ((uint32_t)((ppu_context*)vctx)->lr == 0x0099DCCCu && ez_window_from_cache((uint32_t)((ctx_view*)vctx)->gpr[4])) {
        ((ctx_view*)vctx)->gpr[3] = 0;
        return;
    }
    run_lifted(s_push_orig, vctx);
}

static void zcheck_push(void* vctx)
{
    const uint32_t el = (uint32_t)((ctx_view*)vctx)->gpr[4];
    const uint32_t src = vm_read32(el), dst = vm_read32(el + 4), ssz = vm_read32(el + 8);
    { std::lock_guard<std::mutex> g(s_z_lock); t_z.seq = ++s_z_seq; }
    t_z.dst = dst;
    t_z.keep = vm_read32(el + 12);
    t_z.skip = vm_read32(el + 0x18) & 0xFFFFu;
    t_z.src.assign(vm_base + src, vm_base + src + ssz);
    run_lifted(s_push_orig, vctx);
}

/* cellSpursEventFlagWait override (always installed).
 *
 * The fios loader waits for edgezlib with push -> clear -> wait. Under the LLE libsre the
 * wait returned CELL_SPURS_TASK_ERROR_BUSY ~98% of the time: the flag kept a stale
 * ppuWaitMask (PPU lwarx/stwcx vs SPU GETLLAR/PUTLLC on the same line), so the loader
 * read the output buffer before the SPU wrote it and re-requested blocks forever.
 * For that one call site the wait goes to ps3recomp's HLE, which polls the guest events
 * word and registers no PPU waiter. Every other flag (Multistream, Havok, ...) keeps the
 * real libsre wait -- the HLE one never wakes for Multistream.
 * PS3_EFWAIT_HLE_LR=<hex lr>[,...] overrides the call-site list (default 0x00E7D278). */
extern "C" int32_t cellSpursEventFlagWait(void* eventFlag, void* bits, uint32_t mode);   /* libs/spurs HLE */

static bool efwait_hle_site(uint32_t lr)
{
    static uint32_t s_lr[8]; static int s_n = -1;
    if (s_n < 0) {
        s_n = 0;
        const char* e = getenv("PS3_EFWAIT_HLE_LR");
        if (!e) e = "00E7D278";
        while (*e && s_n < 8) {
            char* end = nullptr;
            unsigned long v = strtoul(e, &end, 16);
            if (end == e) break;
            s_lr[s_n++] = (uint32_t)v;
            if (*end != ',') break;
            e = end + 1;
        }
    }
    for (int i = 0; i < s_n; i++) if (s_lr[i] == lr) return true;
    return false;
}

/* Lost wake-up of the edgezlib SPURS task (NOTES 2026-11-07): after a pause the task sits in
 * WAIT_SIGNAL (taskset.waiting bit set) while a request lies in the ANY2ANY LFQueue, and the LLE
 * push never set its signalled bit. Wait with TryWait and, if the flag has not come for 50 ms,
 * send the task a signal ourselves (_cellSpursSendSignal, LLE export 0xE0A6DBE4) -- a spurious
 * signal only makes it re-check its queue. PS3_EZ_KICK=<taskset hex>:<task> (default
 * 16332C00:0), PS3_EZ_KICK=0 disables (plain blocking HLE wait). */
extern "C" int32_t cellSpursEventFlagTryWait(void* eventFlag, void* bits, uint32_t mode);
extern "C" uint64_t ppu_guest_call(uint32_t opd, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);
/* About one start in fifty stopped here for good (2026-12-24): the task was not "waiting and unsignalled", so the kick
 * above did nothing, and every SPU slept. Then the task set itself has lost its turn: its workload's signal was taken and
 * the set never looked at. Give the workload another one and wake the kernels, what the library does for a new signal.
 * It is harmless when nothing was lost: the policy module looks through its tasks and finds none. The first few times the
 * state goes to the log, to find out who loses it. PS3_EZ_WAKE_MS: how long to wait before that (300). */
static void efwait_wake_taskset(uint32_t ts, uint32_t task, int ms)
{
    static uint32_t s_signal = 0, s_wake = 0; static int s_told = 0;
    if (!s_signal) { s_signal = prx_resolve_export(0x1D2BCA4Bu); s_wake = prx_resolve_export(0x7E4EA023u); }   /* cellSpursSendWorkloadSignal, cellSpursWakeUp */
    const uint32_t spurs = vm_read32(ts + 0x64), wid = vm_read32(ts + 0x74);
    if (!s_signal || !s_wake || !spurs || wid >= 32) return;
    if (s_told < 6) {
        s_told++;
        fprintf(stderr, "[ez-stuck] %d ms, taskset 0x%08X task %u: running %08X ready %08X/%08X enabled %08X signalled %08X waiting %08X; spurs 0x%08X wid %u:",
                ms, ts, task, vm_read32(ts), vm_read32(ts + 0x10), vm_read32(ts + 0x20), vm_read32(ts + 0x30), vm_read32(ts + 0x40), vm_read32(ts + 0x50), spurs, wid);
        fprintf(stderr, " last request %08X %08X %08X %08X %08X %08X %08X %08X lr %08X busy %08X;", t_ez_last[0], t_ez_last[1], t_ez_last[2], t_ez_last[3], t_ez_last[4], t_ez_last[5], t_ez_last[6], t_ez_last[7], t_ez_last[8], t_ez_last[4] ? vm_read32(t_ez_last[4] & ~3u) : 0);
        for (int i = 0; i < 0xC0; i += 4) fprintf(stderr, "%s%08X", i % 16 ? " " : " | ", vm_read32(spurs + i));
        fprintf(stderr, "\n");
    }
    ppu_guest_call(s_signal, spurs, wid, 0, 0, 0, 0, 0, 0);
    ppu_guest_call(s_wake, spurs, 0, 0, 0, 0, 0, 0, 0);
}

static int32_t efwait_with_kick(ppu_context* ctx)
{
    static uint32_t s_ts = 0, s_task = 0; static int s_on = -1;
    static const int s_after = getenv("PS3_EZ_WAKE_MS") ? atoi(getenv("PS3_EZ_WAKE_MS")) : 300;
    if (s_on < 0) {
        const char* e = getenv("PS3_EZ_KICK");
        if (e && e[0] == '0' && !e[1]) s_on = 0;
        else { s_on = 1; s_ts = 0x16332C00u;
               if (e) { char* d; s_ts = (uint32_t)strtoul(e, &d, 16); if (*d == ':') s_task = (uint32_t)strtoul(d + 1, 0, 10); } }
    }
    void* ef = (void*)(uintptr_t)(uint32_t)ctx->gpr[3];
    void* bits = (void*)(uintptr_t)(uint32_t)ctx->gpr[4];
    const uint32_t mode = (uint32_t)ctx->gpr[5];
    if (!s_on) return cellSpursEventFlagWait(ef, bits, mode);
    const uint16_t pattern = (uint16_t)(vm_base[(uint32_t)ctx->gpr[4]] << 8 | vm_base[(uint32_t)ctx->gpr[4] + 1]);
    static uint32_t s_send = 0; if (!s_send) s_send = prx_resolve_export(0xE0A6DBE4u);
    static long s_kicks = 0;
    int next = s_after < 50 ? s_after : 50;          /* when to look for a lost wake-up again */
    /* The title reads its files a block at a time, each one unpacked by a task that needs some 0.1 ms. Looked at once a millisecond,
     * loading a garage or saving a vehicle (1500 blocks, and the picture stands still meanwhile) took seconds. So: every 20 us at
     * first, and only a task that takes longer than PS3_EZ_FAST_US (3000) is asked once a millisecond. */
    static const int s_fast = getenv("PS3_EZ_FAST_US") ? atoi(getenv("PS3_EZ_FAST_US")) : 3000;
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        const int ms = (int)(us / 1000);
        /* TryWait overwrites *bits with the current events on failure too -- restore it. */
        vm_base[(uint32_t)ctx->gpr[4]] = (uint8_t)(pattern >> 8); vm_base[(uint32_t)ctx->gpr[4] + 1] = (uint8_t)pattern;
        const int32_t rc = cellSpursEventFlagTryWait(ef, bits, mode);
        if (rc != (int32_t)0x8041090Au) return rc;            /* not BUSY: done (or a real error) */
        if (ms >= next && s_send) {
            next = ms + (s_after < 50 ? 1 : 50);
            const uint32_t waiting = vm_read32(s_ts + 0x50), signalled = vm_read32(s_ts + 0x40);
            const uint32_t bit = 0x80000000u >> (s_task & 31);
            if ((waiting & bit) && !(signalled & bit)) {
                ppu_guest_call(s_send, s_ts, s_task, 0, 0, 0, 0, 0, 0);
                if (s_kicks++ < 20) fprintf(stderr, "[ez-kick] signalled taskset 0x%08X task %u after %d ms\n", s_ts, s_task, ms);
            } else if (ms >= s_after) efwait_wake_taskset(s_ts, s_task, ms);
        }
        std::this_thread::sleep_for(us < s_fast ? std::chrono::microseconds(20) : std::chrono::microseconds(1000));
    }
}

static void efwait_override(void* vctx)
{
    ppu_context* ctx = (ppu_context*)vctx;
    if (efwait_hle_site((uint32_t)ctx->lr)) {
        int32_t rc = efwait_with_kick(ctx);
        ctx->gpr[3] = (uint64_t)(int64_t)rc;
    } else {
        run_lifted(s_wait_orig, vctx);
    }
    if (!t_z.dst) return;               /* PS3_ZLIB_CHECK bookkeeping below */
    std::vector<char> out(0x10000);
    const int n = stbi_zlib_decode_noheader_buffer(out.data(), (int)out.size(),
                      (const char*)t_z.src.data(), (int)t_z.src.size());
    std::lock_guard<std::mutex> g(s_z_lock);
    if (n <= 0) {
        if (s_z_undecodable++ < 4)
            fprintf(stderr, "[zcheck] #%u dst=0x%08X: host inflate failed (%d)\n", t_z.seq, t_z.dst, n);
    } else {
        uint32_t bad = 0, first = 0xFFFFFFFFu;
        const int lo = (int)t_z.skip, hi = std::min(n, (int)(t_z.skip + t_z.keep));
        for (int i = lo; i < hi; i++)
            if ((uint8_t)out[i] != vm_base[t_z.dst + i - lo]) { if (first == 0xFFFFFFFFu) first = (uint32_t)(i - lo); bad++; }
        if (bad) {
            if (s_z_bad++ < 12)
                fprintf(stderr, "[zcheck] #%u dst=0x%08X MISMATCH %u/%d bytes, first at +0x%X\n",
                        t_z.seq, t_z.dst, bad, n, first);
        } else {
            s_z_ok++;
        }
        if (((s_z_ok + s_z_bad) % 500) == 0)
            fprintf(stderr, "[zcheck] blocks ok=%u bad=%u undecodable=%u pushes=%u\n",
                    s_z_ok, s_z_bad, s_z_undecodable, s_z_seq);
    }
    t_z.dst = 0;
}

static void (*orig_of(uint32_t nid))(void*)
{
    const uint32_t opd = prx_resolve_export(nid);
    if (!opd) return nullptr;
    const uint32_t code = vm_read32(opd);
    for (uint64_t i = 0; i < libsre_function_table_count; i++)
        if (libsre_function_table[i].addr == code) return libsre_function_table[i].func;
    return nullptr;
}

static void install_overrides(bool zcheck)
{
    const uint32_t kPush = 0x8A85674Du, kWait = 0x373523D4u, kBase = 0x30F00000u, kToc = 0x30039AB0u;
    s_wait_orig = orig_of(kWait);
    s_push_orig = orig_of(kPush);
    if (!s_wait_orig || !s_push_orig) { fprintf(stderr, "[lle-fix] libsre push/wait not found\n"); return; }
    /* OPDs {code, toc} at +0x0 (push) / +0x8 (wait), code stubs at +0x20 / +0x30 */
    static uint8_t img[0x40];
    const uint32_t w[4] = { kBase + 0x20, kToc, kBase + 0x30, kToc };
    for (int k = 0; k < 4; k++)
        for (int b = 0; b < 4; b++) img[k * 4 + b] = (uint8_t)(w[k] >> (24 - 8 * b));
    const prx_func_entry fn[2] = { { kBase + 0x20, zcheck ? zcheck_push : ez_push, "ez_push" },
                                          { kBase + 0x30, efwait_override, "efwait_override" } };
    static const prx_export ex_all[2] = { { kWait, 0x8 }, { kPush, 0x0 } };
    prx_module pm = {};
    pm.name = "lle-fix"; pm.base = kBase; pm.image = img; pm.image_size = sizeof img;
    pm.funcs = fn; pm.func_count = 2; pm.exports = ex_all; pm.export_count = 2;
    prx_load_module(&pm, reg);
    fprintf(stderr, "[lle-fix] cellSpursEventFlagWait override installed%s\n",
            zcheck ? " (+ PS3_ZLIB_CHECK push wrapper)" : "");
}

extern "C" void ps3_load_prx_modules(void)
{
    const char* dir = getenv("PS3_LLE_DIR");
    if (!dir || !*dir) dir = "firmware";
    for (const LleModule& m : kModules)
        if (wanted(m.name)) load_one(m, dir);
    install_overrides(getenv("PS3_ZLIB_CHECK") != nullptr);
}
