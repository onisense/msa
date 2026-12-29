#!/usr/bin/env python3
"""Exercise ppu_loader.cpp store-conditionals against the real SPU bitmap
and notification path without needing a generated ppu_recomp.h.
"""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SETUP = r"""
#include <atomic>
#include <thread>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "win32_compat.h"
#include "spu_coherency.h"
#include "spu_coh_bitmap.h"
#include "ps3emu/log_first.h"
#define PPU_THREAD_LOCAL thread_local
struct ppu_context { uint64_t reserve_addr, thread_id, lr; };
static ppu_context ctx[5];
static spu_context spu;
static int wakes, watched;
extern "C" void spu_ch_wake(spu_context*) { ++wakes; }
static void on_write(void*) { ++watched; }
alignas(128) static uint8_t mem[512];
extern "C" {
uint8_t* vm_base = mem;
thread_local ppu_context* g_active_ctx = ctx;
uint32_t g_ww_lo, g_ww_hi;
void (*g_line_tap)(uint32_t); uint32_t g_line_tap_lo, g_line_tap_n;
void ppu_ww_note_atomic(uint32_t, uint32_t, int, void*) { abort(); }
}
"""
CHECKS = r"""
static void reserve_peers() {
    ctx[0].reserve_addr = 128;
    ctx[1].reserve_addr = 132;
    ctx[2].reserve_addr = 252;
    ctx[3].reserve_addr = 256;
    ctx[4].reserve_addr = 128;
}
static void check_reused_context_registration() {
    std::atomic<unsigned> done{0};
    std::thread writers[12];
    for (unsigned t = 0; t < 12; ++t) {
        writers[t] = std::thread([&, t] {
            for (unsigned k = 0; k < 256; ++k)
                ppu_resv_register(ctx + ((k + t) % 4));
            done.fetch_add(1, std::memory_order_release);
        });
    }
    /* A reader that sees a count must see every slot it covers and never see
     * a duplicate, even while other hosts publish first registrations. */
    do {
        const long n = ppu_resv_ctx_count();
        assert(n <= 4);
        for (long i = 0; i < n; ++i) {
            assert(g_resv_ctxs[i] >= ctx && g_resv_ctxs[i] < ctx + 4);
            for (long j = 0; j < i; ++j) assert(g_resv_ctxs[i] != g_resv_ctxs[j]);
        }
    } while (done.load(std::memory_order_acquire) != 12);
    for (auto& w : writers) w.join();
    assert(ppu_resv_ctx_count() == 4);

    /* Many prior starts do not prevent a genuinely new context from becoming
     * visible to the real coherence/CAS checks below. */
    ppu_resv_register(ctx + 4);
    assert(ppu_resv_ctx_count() == 5);
    assert(g_resv_store_active == (getenv("PPU_RESV_STORE") ? 1 : 0));
}
int main() {
    check_reused_context_registration();
    const bool always = ppu_cas_lockline_always();
    for (int i = 4; i >= 0; --i) {                             /* each thread's first on a line only makes it known (ppu_cas_first_on_line) */
        reserve_peers(); g_active_ctx = ctx + i; ctx[i].reserve_addr = 128;
        assert(!ppu_stdcx64(128, 0, 0x0102030405060708ull));
    }
    reserve_peers();
    assert(ppu_stdcx64(128, 0, 0x0102030405060708ull));
    assert(mem[128] == 1 && mem[135] == 8);
    assert(ctx[0].reserve_addr == PPU_RESV_INVALID);
    assert(ctx[1].reserve_addr == PPU_RESV_INVALID);
    assert(ctx[2].reserve_addr == PPU_RESV_INVALID);
    assert(ctx[3].reserve_addr == 256);
    assert(ctx[4].reserve_addr == PPU_RESV_INVALID);

    spu_coh_watch watch = {};
    spu_lockline_lock();
    spu_coh_watch_add(&watch, 248, on_write, nullptr);
    spu_coh_reserve(&spu, 128);
    spu.resv_valid = 1;
    spu.resv_ea = 128;
    spu_lockline_unlock();
    reserve_peers();
    assert(!ppu_stwcx32(128, 0, 1));
    assert(!wakes && !watched && spu.resv_valid && ctx[4].reserve_addr == 128);
    assert(ppu_stwcx32(128, 0x01020304, 0x01020304));
    assert(wakes == 1 && watched == 1 && !spu.resv_valid && (spu.event_status & SPU_EVENT_LR));
    assert(ctx[0].reserve_addr == PPU_RESV_INVALID && ctx[4].reserve_addr == PPU_RESV_INVALID);
    assert(ctx[1].reserve_addr == PPU_RESV_INVALID && ctx[2].reserve_addr == PPU_RESV_INVALID);
    assert(ctx[3].reserve_addr == 256);
    g_active_ctx = ctx + 4;
    assert(!ppu_stwcx32(128, 0x01020304, 0));
    assert(watched == 1);
    reserve_peers();
    assert(ppu_stdcx64(128, 0x0102030405060708ull, 0));
    assert(watched == 2 && wakes == 1 && ctx[3].reserve_addr == 256);
    assert(ctx[0].reserve_addr == PPU_RESV_INVALID && ctx[1].reserve_addr == PPU_RESV_INVALID);
    spu_lockline_lock();
    spu_coh_watch_remove(&watch);
    spu_lockline_unlock();
    spu_coh_unregister(&spu);
    printf("PPU_CAS_LOCKLINE=%d: word, doubleword, ABA, SPU and watch passed\n", always);
}
"""


def main():
    src = (ROOT / "runtime/ppu/ppu_loader.cpp").read_text()
    registration = src[src.index("extern \"C\" PPU_THREAD_LOCAL ppu_context* g_active_ctx;"):
                       src.index("/* Where every guest thread is")]
    cas = src[src.index("/* Break every reservation on ea's word"):
              src.index("/* ---- page-guard watchpoint")]
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        (work / "test.cpp").write_text(SETUP + registration + cas + CHECKS)
        flags = ["-O2", "-Iinclude", "-Iruntime/spu", "-Iruntime/platform"]
        subprocess.run([os.getenv("CC", "clang"), *flags, "-std=gnu17", "-c",
                        "runtime/spu/spu_coherency.c", "-o", work / "coh.o"], check=True, cwd=ROOT)
        subprocess.run([os.getenv("CXX", "clang++"), *flags, "-std=gnu++17", work / "test.cpp",
                        work / "coh.o", "-pthread", "-o", work / "test"], check=True, cwd=ROOT)
        for always in ["0", "1"]:
            for plain in [False, True]:
                env = dict(os.environ, PPU_CAS_LOCKLINE=always)
                env.pop("PPU_RESV_OFF", None)
                env.pop("PPU_RESV_STORE", None)
                if plain:
                    env["PPU_RESV_STORE"] = "1"
                subprocess.run([work / "test"], check=True, env=env, timeout=10)


if __name__ == "__main__":
    main()
