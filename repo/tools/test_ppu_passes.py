#!/usr/bin/env python3
"""ppu_flags.py and ppu_regs.py on a small program: the same results as the plain lift, and running a pass twice changes
nothing.

Four functions with what the passes have to get right: a loop on a compare, a carry chain, a value a callee leaves in a
volatile register that its caller reads, a condition bit and a volatile register handed to another piece of a split
function, a call through a pointer, and single-precision arithmetic. The program is lifted, compiled and run three
times: as lifted, after the first pass, after both. (tools/dev/ppu_diff of a port does this with a whole title.)

Usage:  python3 repo/tools/test_ppu_passes.py          (needs clang++ or g++)
"""
import glob
import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, TOOLS)

import ppu_disasm                       # noqa: E402
from ppu_lifter import PPULifter        # noqa: E402


def d(op, rt, ra, si): return op << 26 | rt << 21 | ra << 16 | (si & 0xFFFF)
def x(rt, ra, rb, xo): return 31 << 26 | rt << 21 | ra << 16 | rb << 11 | xo << 1
def a(frt, fra, frb, frc, xo): return 59 << 26 | frt << 21 | fra << 16 | frb << 11 | frc << 6 | xo << 1
def addi(rt, ra, si): return d(14, rt, ra, si)
def addic(rt, ra, si): return d(12, rt, ra, si)
def lwz(rt, off, ra): return d(32, rt, ra, off)
def stw(rt, off, ra): return d(36, rt, ra, off)
def lfs(rt, off, ra): return d(48, rt, ra, off)
def stfs(rt, off, ra): return d(52, rt, ra, off)
def cmpwi(cr, ra, si): return 11 << 26 | cr << 23 | ra << 16 | (si & 0xFFFF)
def add(rt, ra, rb): return x(rt, ra, rb, 266)
def addc(rt, ra, rb): return x(rt, ra, rb, 10)
def adde(rt, ra, rb): return x(rt, ra, rb, 138)
def bc(bo, bi, rel): return 16 << 26 | bo << 21 | bi << 16 | (rel & 0xFFFC)
def b(rel, link=0): return 18 << 26 | (rel & 0x3FFFFFC) | link


BLR, BCTRL = 0x4E800020, 0x4E800421
MFLR31, MTLR31, MTCTR3 = x(31, 8, 0, 339), x(31, 8, 0, 467), x(3, 9, 0, 467)
FNS = {
    0x10000: [addi(9, 0, 0), add(9, 9, 3), addic(3, 3, -1), cmpwi(7, 3, 0), bc(4, 30, -12),     # r9 = 1 + .. + r3
              MFLR31, add(3, 9, 9), addi(10, 0, 5), b(0x1000 - 0x20, 1), add(3, 3, 9), add(3, 3, 10), # r9, r10: the callee's
              lfs(1, 0, 4), lfs(2, 4, 4), a(1, 1, 2, 2, 29), a(1, 1, 2, 0, 18), stfs(1, 8, 4),  # f1 = (f1*f2+f2)/f2
              stw(3, 12, 4), addi(5, 0, 77), addi(3, 0, 0x123), MTCTR3, BCTRL,                  # through a pointer
              stw(3, 16, 4 + 26), MTLR31, BLR],
    0x11000: [addi(9, 3, 5), addi(8, 0, -1), addc(10, 8, 9), adde(9, 9, 9),                     # carry out of the first
              cmpwi(6, 3, 100), addi(7, 0, 40), b(0x1000 - 0x18)],                              # cr6 and r7 go along
    0x12000: [bc(12, 24, 12), add(3, 3, 7), BLR, addi(3, 3, 1), b(0x1000 - 0x10)],
    0x13000: [add(3, 3, 9), addi(10, 3, 9), BLR],                                               # r10 is for 0x10000
}
MAIN = '''
#include "ppu_recomp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
extern "C" {
uint8_t* vm_base; PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*); PPU_THREAD_LOCAL ppu_context* g_active_ctx;
#undef vm_read8
#undef vm_read16
#undef vm_read32
#undef vm_read64
#undef vm_write8
#undef vm_write16
#undef vm_write32
#undef vm_write64
#define A(n, T, S) T vm_read##n(uint64_t a) { T v; memcpy(&v, vm_base + (uint32_t)a, sizeof v); return S(v); } \\
                   void vm_write##n(uint64_t a, T v) { v = S(v); memcpy(vm_base + (uint32_t)a, &v, sizeof v); }
A(8, uint8_t, ) A(16, uint16_t, __builtin_bswap16) A(32, uint32_t, __builtin_bswap32) A(64, uint64_t, __builtin_bswap64)
int ppu_stwcx32(uint64_t, uint32_t, uint32_t) { return 0; } int ppu_stdcx64(uint64_t, uint64_t, uint64_t) { return 0; }
uint64_t ppu_timebase_now(void) { return 0; }
void ps3_hle_call(unsigned, ppu_context*) {}
void ps3_indirect_call(ppu_context* c) { printf("call %x r3 %llx r5 %llx\\n", (unsigned)c->ctr, (unsigned long long)c->gpr[3], (unsigned long long)c->gpr[5]);
    c->gpr[3] = c->gpr[5] * 3; for (int r = 6; r < 13; ++r) c->gpr[r] = 0xBAD0 + r; }
void ps3_indirect_call_to(ppu_context* c, uint32_t) { ps3_indirect_call(c); }
int vm_inline_ok, vm_inline_st_ok; uint32_t ppu_vm_size = 1u << 20, ppu_hle_inject_base, g_barrier_sync_watch, g_null_sweep_hi;
const unsigned char* g_spu_coh_bits; const unsigned char g_spu_coh_map[4 << 20] = {0};
}
void lv2_syscall(PPU_CTX) {}
int main()
{
    vm_base = (uint8_t*)mmap(0, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    for (int n = 1; n < 40; ++n) {
        ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[1] = 0x8000; c.gpr[3] = n; c.gpr[4] = 0x4000; c.gpr[30] = 0x5000; c.lr = 0x77;
        vm_write32(0x4000, 0x3F800000u + n * 0x54321); vm_write32(0x4004, 0x40490FDBu - n * 0x12345);
        func_00010000(&c); while (g_trampoline_fn) { auto f = g_trampoline_fn; g_trampoline_fn = nullptr; f(&c); }
        printf("%d: r3 %llx lr %llx f1 %a mem %08x %08x %08x\\n", n, (unsigned long long)c.gpr[3], (unsigned long long)c.lr, c.fpr[1],
               vm_read32(0x4008), vm_read32(0x400C), vm_read32(0x5010));
    }
}
'''


def run(cc, d_):
    with open(os.path.join(d_, 'main.cpp'), 'w') as f:
        f.write(MAIN)
    exe = os.path.join(d_, 'prog')
    inc = [os.path.join(TOOLS, '..', 'include'), os.path.join(TOOLS, '..', 'runtime', 'ppu')]
    subprocess.run([cc, '-O2', '-w', '-std=gnu++20', '-fno-strict-aliasing', '-fwrapv', '-ffp-contract=off', '-march=x86-64-v3',
                    '-I' + d_] + ['-I' + i for i in inc] + sorted(glob.glob(d_ + '/*.cpp')) + ['-o', exe, '-lm'], check=True)
    return subprocess.run([exe], check=True, capture_output=True, text=True).stdout


def text(d_):
    out = ''
    for p in sorted(glob.glob(d_ + '/ppu_recomp*.cpp')):
        with open(p) as f:
            out += f.read()
    return out


def main():
    cc = shutil.which('clang++') or shutil.which('g++')
    if not cc:
        print('no C++ compiler: skipped')
        return 0
    with tempfile.TemporaryDirectory() as t:
        dirs = [os.path.join(t, n) for n in ('lift', 'flags', 'regs')]
        for q in dirs:
            os.mkdir(q)
        lifter = PPULifter(prefix='')
        lifter.function_entries = set(FNS)
        for at, words in FNS.items():
            lifter.lift_function([ppu_disasm.decode(w, at + 4 * i) for i, w in enumerate(words)], at, at + 4 * len(words))
        for q in dirs:
            with open(os.path.join(q, 'ppu_recomp.h'), 'w') as f:
                f.write(lifter.emit_header())
        lifter.write_source_files(dirs[0])
        for i, tool in ((1, 'ppu_flags.py'), (2, 'ppu_regs.py')):
            subprocess.run([sys.executable, os.path.join(TOOLS, tool), dirs[i - 1], '--out', dirs[i]], check=True, stdout=subprocess.DEVNULL)
            before = text(dirs[i])
            subprocess.run([sys.executable, os.path.join(TOOLS, tool), dirs[i]], check=True, stdout=subprocess.DEVNULL)
            assert text(dirs[i]) == before, tool + ' changed its own output'
        assert 'ctx->cr' in text(dirs[0]) and '_cb' in text(dirs[1]) and 'gv9' in text(dirs[2])
        results = [run(cc, q) for q in dirs]
        assert len(results[0].splitlines()) == 78, results[0]
        for name, r in zip(('ppu_flags.py', 'ppu_regs.py'), results[1:]):
            assert r == results[0], name + ' changed what the program does'
    print('ok: the passes keep what the program does')
    return 0


if __name__ == '__main__':
    sys.exit(main())
