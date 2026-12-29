#!/usr/bin/env python3
"""sys_lwcond_t layout in the context-style HLE (runtime/ppu/ppu_sysprx.cpp).

sys_lwcond_t is 8 bytes: +0x00 u32 lwmutex EA, +0x04 u32 lwcond queue id (the
same layout libs/system/sysPrxForUser.h declares as sys_lwcond_t_hle). Builds
the real sys_lwcond_create and sys_lwcond_wait (pulled verbatim out of
ppu_sysprx.cpp) into a small host program over stubbed guest memory, creates
an lwcond, and checks:
  - +0x00 holds the lwmutex EA, +0x04 a nonzero id;
  - nothing is written past the 8-byte structure;
  - sys_lwcond_wait finds the lwmutex the lwcond was created with
  - a movie buffer waiter needs its own signal, handles stop and respects
    a short explicit timeout.
"""
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def extract(src, name):
    m = re.search(r'static void %s\(ppu_context\* ctx\)\s*\{' % name, src)
    assert m, name + ' not found'
    i, depth = m.end(), 1
    while depth:
        depth += {'{': 1, '}': -1}.get(src[i], 0)
        i += 1
    return src[m.start():i]


HARNESS = r'''
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <thread>
#include <cstdlib>
static uint8_t mem[0x600000];
static uint8_t vm_read8(uint32_t a) { return mem[a]; }
static void vm_write32(uint32_t a, uint32_t v) { for (int i = 0; i < 4; i++) mem[a + i] = (uint8_t)(v >> (24 - 8 * i)); }
static void vm_write64(uint32_t a, uint64_t v) { vm_write32(a, (uint32_t)(v >> 32)); vm_write32(a + 4, (uint32_t)v); }
static uint32_t vm_read32(uint32_t a) { return (uint32_t)mem[a] << 24 | mem[a + 1] << 16 | mem[a + 2] << 8 | mem[a + 3]; }
static uint64_t vm_read64(uint32_t a) { return (uint64_t)vm_read32(a) << 32 | vm_read32(a + 4); }
struct ppu_context { uint64_t gpr[32]; uint32_t thread_id; uint64_t lr; };
/* Provide a slot just for the movie test. The layout probe records its EA. */
%s
static uint32_t s_asked = 0xFFFFFFFFu;
struct LwmSlot {};
static LwmSlot slot;
static std::atomic<bool> unlocked(false);
static const uint32_t base = 0x10000, mutex_ea = base + 0x580010, cv_ea = base + 0x580028;
static struct LwmSlot* lwm_slot(uint32_t lwmutex) { s_asked = lwmutex; return lwmutex == mutex_ea ? &slot : nullptr; }
static void lwm_release(struct LwmSlot*) { unlocked = true; }
static int lwm_acquire(struct LwmSlot*, uint64_t) { return 1; }
static void Sleep(unsigned) {}
static void ppu_thread_note_block(uint64_t) {}
%s
%s
%s
int main() {
    const uint32_t LWC = 0x1000, MTX = 0x2468;
    memset(mem, 0xAA, sizeof mem);
    ppu_context c = {};
    c.gpr[3] = LWC; c.gpr[4] = MTX; c.gpr[5] = 0x3000;
    sys_lwcond_create(&c);
    int fails = 0;
    uint32_t w0 = vm_read32(LWC), w4 = vm_read32(LWC + 4);
    int ok = w0 == MTX && w4 != 0 && w4 != 0xAAAAAAAAu && c.gpr[3] == 0;
    printf("[%%s] create: +0x00 = 0x%%08X (lwmutex 0x%%08X), +0x04 = 0x%%08X (queue id)\n",
           ok ? "PASS" : "FAIL", w0, MTX, w4);
    fails += !ok;
    int guard = 1;
    for (int i = 8; i < 16; i++) guard &= mem[LWC + i] == 0xAA;
    printf("[%%s] create: nothing written past the 8-byte sys_lwcond_t\n", guard ? "PASS" : "FAIL");
    fails += !guard;
    c = ppu_context{}; c.gpr[3] = LWC;
    sys_lwcond_wait(&c);
    ok = s_asked == MTX;
    printf("[%%s] wait: uses lwmutex 0x%%08X\n", ok ? "PASS" : "FAIL", s_asked);
    fails += !ok;
    // A long initial refill must not get a second producer at the
    // legacy 20 ms poll. Hold the signal back across multiple polls.
    vm_write32(cv_ea, mutex_ea);
    mem[base + 0x580033] = 0;
    vm_write32(mutex_ea, 36);
    vm_write32(mutex_ea + LWM_RECUR, 2);
    c = ppu_context{}; c.thread_id = 36; c.lr = 0x00DFCE30u;
    c.gpr[28] = base; c.gpr[3] = cv_ea;
    std::atomic<bool> returned(false);
    std::thread reader([&] { sys_lwcond_wait(&c); returned = true; });
    while (!unlocked.load()) std::this_thread::yield();
    lwc_signal(cv_ea + 8, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(130));
    const bool early = returned.load();
    lwc_signal(cv_ea, false);
    reader.join();
    ok = !early && c.gpr[3] == 0 && vm_read32(mutex_ea) == 36 && vm_read32(mutex_ea + LWM_RECUR) == 2;
    printf("[%%s] read-ahead waits for its own signal and restores ownership\n", ok ? "PASS" : "FAIL");
    fails += !ok;
    // Even at this call site a real timeout must take the generic path.
    c.gpr[3] = cv_ea;
    c.gpr[4] = 3000;
    sys_lwcond_wait(&c);
    ok = (uint32_t)c.gpr[3] == 0x8001000Bu;
    printf("[%%s] timed wait expires\n", ok ? "PASS" : "FAIL");
    fails += !ok;
    c.gpr[4] = 0;
    // A stop requested before the wait must also be observed.
    mem[base + 0x580033] = 1;
    c.gpr[3] = cv_ea;
    sys_lwcond_wait(&c);
    ok = c.gpr[3] == 0;
    printf("[%%s] pre-existing stop ends the wait\n", ok ? "PASS" : "FAIL");
    fails += !ok;
    return fails ? 1 : 0;
}
'''


def main():
    cxx = os.environ.get('CXX') or shutil.which('c++') or shutil.which('g++') or shutil.which('clang++')
    if not cxx:
        print('SKIP: no C++ compiler')
        return
    src = (ROOT / 'runtime/ppu/ppu_sysprx.cpp').read_text()
    offsets = '\n'.join(re.findall(r'^#define LWM_(?:OWNER|RECUR)\s+\S+', src, re.M))
    start = src.index('#include <mutex>', src.index('static void sys_lwcond_destroy'))
    helpers = src[start:src.index('static void sys_lwcond_signal(', start)]
    code = HARNESS % (offsets + '\n' + re.search(r'^static uint32_t s_lwcond_id = \S+;', src, re.M).group(0), extract(src, 'sys_lwcond_create'), helpers,
                      extract(src, 'sys_lwcond_wait'))
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 't.cpp'
        exe = Path(tmp) / 't'
        c.write_text(code)
        r = subprocess.run([cxx, '-std=c++17', '-pthread', '-O1', '-w', str(c), '-o', str(exe)], capture_output=True, text=True)
        if r.returncode:
            print(r.stderr[-2000:])
            raise SystemExit('FAIL: harness did not compile')
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=8,
                           env=dict(os.environ, MSA_MOVIE_WAIT='1', PS3_LWCOND_POLL='0'))
        print(r.stdout, end='')
        if r.returncode:
            raise SystemExit('FAIL: sys_lwcond_t layout')
    print('PASS: sys_lwcond_t is +0x00 lwmutex EA, +0x04 queue id')


if __name__ == '__main__':
    main()
