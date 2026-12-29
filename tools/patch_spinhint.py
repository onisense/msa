#!/usr/bin/env python3
"""Give the Cell's spin-wait hint its delay back in the generated PPU source. Idempotent;
re-run after every PPU lift (setup_linux.sh does).

`or 31,31,31` is the Cell's db8cyc: "delay this thread 8 cycles". The lifter emits it as
`r31 = r31 | r31`, a no-op, so a guest spin loop built from it -- MotorStorm's lock acquire
func_0063C1D4 spins 200 rounds of 16 of them (~8 us on a PS3) before it backs off with
usleep(250) -- gives up after a fraction of a microsecond on the host and sleeps the full
250 us (plus the host's sleep overshoot) while the holder lets go a few us later. The main
thread lost ~25% of a race frame that way.

Each run of consecutive hints becomes one PS3_SPIN_HINT() -- an x86 PAUSE, ~40 ns, which is
what 16 hints (128 Cell cycles at 3.2 GHz) take.

Usage: python3 -I tools/patch_spinhint.py [recompiled_dir]
"""
import glob
import re
import sys
from pathlib import Path

HINT = re.compile(rb"^([ \t]*)ctx->gpr\[31\] = ctx->gpr\[31\] \| ctx->gpr\[31\];(\r?\n)", re.M)
RUN = re.compile(rb"(?:^[ \t]*ctx->gpr\[31\] = ctx->gpr\[31\] \| ctx->gpr\[31\];\r?\n)+", re.M)
DEFINE = b"""#ifndef PS3_SPIN_HINT   /* tools/patch_spinhint.py: Cell db8cyc (or 31,31,31) */
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#define PS3_SPIN_HINT() _mm_pause()
#elif defined(__aarch64__)
#define PS3_SPIN_HINT() __asm__ __volatile__("yield")
#else
#define PS3_SPIN_HINT() ((void)0)
#endif
#endif
"""


def main():
    root = Path(sys.argv[1] if len(sys.argv) > 1 else "recompiled")
    runs = files = 0
    for f in sorted(glob.glob(str(root / "ppu_recomp_*.cpp"))):
        data = Path(f).read_bytes()
        if not HINT.search(data):
            continue

        def one(m):
            first = HINT.match(m.group(0))
            return first.group(1) + b"PS3_SPIN_HINT();" + first.group(2)

        data, n = RUN.subn(one, data)
        if b"#ifndef PS3_SPIN_HINT" not in data:
            inc = b'#include "ppu_recomp.h"'
            i = data.index(inc) + len(inc)
            nl = b"\r\n" if data[i:i + 2] == b"\r\n" else b"\n"
            data = data[:i] + nl + DEFINE.replace(b"\n", nl) + data[i + len(nl):]
        Path(f).write_bytes(data)
        runs += n
        files += 1
    print(f"spin hints: {runs} runs in {files} files")


if __name__ == "__main__":
    main()
