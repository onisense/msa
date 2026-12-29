#!/usr/bin/env python3
"""Lost updates on a line written by PPU threads, SPUs and host code at once (runtime/ppu/tests/test_line_atomics.cpp).
KEEP=<file> keeps the program; N=<n> sets its length."""
import os, subprocess, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_ppu_scaffold import stub_header  # noqa: E402
ROOT = Path(__file__).resolve().parents[1]
SPU = "spu_drain spu_lockstep spu_coherency spu_workload spurs_policy spurs_job spu_tsp_weak spu_vm_pagemap spurs_policy_blob_weak spu_interp spu_jobrec spu_timeline".split()

def main():
    with tempfile.TemporaryDirectory(prefix='line-atomics-') as tmp:
        tmp = Path(tmp); (tmp / 'ppu_recomp.h').write_text(stub_header())
        inc = ['-I' + str(tmp)] + ['-I' + str(ROOT / d) for d in ('include', 'runtime/spu', 'runtime/platform')]
        c = [ROOT / 'runtime/ppu/tests/test_line_atomics_spu.c', ROOT / 'runtime/platform/win32_compat.c'] + [ROOT / f'runtime/spu/{n}.c' for n in SPU]
        cpp = [ROOT / 'runtime/ppu/ppu_loader.cpp', ROOT / 'runtime/ppu/tests/test_line_atomics.cpp']
        jobs = []
        for f in c + cpp:
            o = tmp / (f.name + '.o'); cc = ['clang', '-std=gnu17'] if f.suffix == '.c' else ['clang++', '-std=c++17']
            jobs.append((o, subprocess.Popen(cc + ['-O2', '-w', '-g', '-ffunction-sections', '-fdata-sections', *inc, '-c', str(f), '-o', str(o)])))
        assert all(p.wait() == 0 for _, p in jobs)
        subprocess.run(['clang++', *[str(o) for o, _ in jobs], '-Wl,--gc-sections', '-pthread', '-ldl', '-lm', '-o', str(tmp / 'test')], check=True)
        keep = os.environ.get('KEEP')
        if keep: subprocess.run(['cp', str(tmp / 'test'), keep])
        r = subprocess.run([str(tmp / 'test')], timeout=120, stdout=subprocess.PIPE, text=True)
        print(r.stdout, end=''); raise SystemExit(r.returncode)

if __name__ == '__main__':
    main()
