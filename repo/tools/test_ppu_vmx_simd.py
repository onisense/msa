#!/usr/bin/env python3
"""ppu_simd_rewrite.py on real lifted lines: the old statement and the new one must do the same.

    test_ppu_vmx_simd.py <dir with old output> [lines per kind, default 400]

Takes lines of every kind out of the lifted files, compiles old and new side by side, runs both on random
registers and memory, and compares every register. Needs clang and an AVX2 host.
"""
import glob
import os
import random
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import ppu_simd_rewrite as R  # noqa: E402

HEAD = r'''
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "ppu_vmx.h"
#ifndef VMX_SIMD_FLOAT
#error "nothing to compare without AVX2"
#endif
typedef struct { uint64_t gpr[32]; _Alignas(16) uint8_t vr[32][16]; uint32_t vscr; } ppu_context;
static uint8_t* vm_base;
static uint64_t s = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 16); }
typedef void (*fn)(ppu_context*);
'''
MAIN = r'''
int main(void) {
    enum { N = sizeof old_f / sizeof old_f[0], MEM = 1 << 20 };
    vm_base = aligned_alloc(4096, MEM);
    for (int i = 0; i < MEM; i++) vm_base[i] = (uint8_t)rnd();
    long runs = 0, bad = 0;
    for (int f = 0; f < N; f++)
        for (int k = 0; k < 3000; k++) {
            static ppu_context a, b;
            for (int i = 0; i < 32; i++) a.gpr[i] = 4096u + rnd() % (MEM / 2 - 8192);
            for (unsigned i = 0; i < sizeof a.vr; i++) ((uint8_t*)a.vr)[i] = (uint8_t)rnd();
            b = a; old_f[f](&a); new_f[f](&b); runs++;
            if (memcmp(&a, &b, sizeof a) && bad++ < 5) printf("differs: %s\n", text[f]);
        }
    printf("%d lines, %ld runs, %ld differ\n", N, runs, bad);
    return bad != 0;
}
'''


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    per, kinds = int(sys.argv[2]) if len(sys.argv) > 2 else 400, {}
    for path in glob.glob(os.path.join(sys.argv[1], '*.cpp')) + glob.glob(os.path.join(sys.argv[1], '*.c')):
        with open(path, encoding='utf-8') as f:
            for line in f:
                if R.HINT.search(line):
                    for name, pattern, _ in R.RULES:
                        m = pattern.search(line)
                        if m:
                            kinds.setdefault(name, set()).add(m[0])
    random.seed(1)
    lines = []
    for name, found in sorted(kinds.items()):
        found = sorted(found)
        random.shuffle(found)
        print(f'{name}: {len(found)} different lines, {min(per, len(found))} taken')
        lines += found[:per]
    if len(kinds) != len(R.RULES):
        sys.exit('not every kind found: is this the old output?')
    out = [HEAD]
    for i, l in enumerate(lines):
        new = R.rewrite(l)
        assert new != l
        out.append(f'static void o{i}(ppu_context* ctx) {{ {l} }}\nstatic void n{i}(ppu_context* ctx) {{ {new} }}\n')
    n = range(len(lines))
    out.append('static const fn old_f[] = {%s};\n' % ','.join(f'o{i}' for i in n))
    out.append('static const fn new_f[] = {%s};\n' % ','.join(f'n{i}' for i in n))
    out.append('static const char* const text[] = {%s};\n' % ','.join('"%s"' % R.rewrite(l) for l in lines))
    out.append(MAIN)
    with tempfile.TemporaryDirectory() as d:
        src, exe = os.path.join(d, 't.c'), os.path.join(d, 't')
        with open(src, 'w') as f:
            f.write(''.join(out))
        subprocess.run(['clang', '-std=gnu17', '-O2', '-march=x86-64-v3', '-w', '-I',
                        os.path.join(HERE, '..', 'runtime', 'ppu'), '-o', exe, src, '-lm'], check=True)
        sys.exit(subprocess.run([exe]).returncode)


if __name__ == '__main__':
    main()
