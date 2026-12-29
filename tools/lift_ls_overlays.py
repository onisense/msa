#!/usr/bin/env python3
"""
Lift SPU code that only exists in local store at run time, from the firmware file it comes from or an LS dump.

Some code reaches local store from game data, not from any image in EBOOT or
in the readable disc files: Multistream's MP3 task streams its decoder into its
own data area (LS 0x1A900..0x256C0, from a heap buffer the PPU fills from an
archive). With no lift, every MP3 frame decoded in the SPU interpreter -- the
largest interpreted load left in a race after the Havok tasks were lifted.

Each entry of tools/spu_seeds/ls_overlays.json names a range of an LS dump
(taken with SPU_DUMP_LS_STEP=<page>:<path> while that code runs) and the entry
points the interpreter saw there (SPU_INTERP_ENTRIES). The range is saved under
spu_programs/lsovl/<name>.bin (the dump itself is not needed again), lifted at
its LS address, and registered as a positional overlay: its functions dispatch
only while local store holds exactly these bytes there (all-zero quadwords are
wildcards), so a different body at that address falls back to the interpreter.
Calls out of the range go through the dispatcher.

Usage: python3 tools/lift_ls_overlays.py [--dump-dir DIR]
       (DIR holds the dumps named in the json; only needed when a .bin is missing)
"""
import argparse, hashlib, json, os, re, struct, subprocess, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "repo", "tools"))
from wrap_spu_elf import wrap  # noqa: E402

LIFTER = os.path.join(ROOT, "repo", "tools", "spu_lifter.py")
IMAGE_BASE = 360   # clear of jobmods (200+), DSP (300+), PIC jobmods (320+), Havok (340+)


def entries(code, lo, seeds):
    """Seeds, plus every instruction after a `bi $lr` (skipping nop/lnop)."""
    out = {int(s, 0) for s in seeds}
    words = [struct.unpack_from(">I", code, i)[0] for i in range(0, len(code) - 3, 4)]
    for i, w in enumerate(words):
        if w == 0x35000000:
            j = i + 1
            while j < len(words) and words[j] in (0x40200000, 0x00200000):
                j += 1
            if j < len(words):
                out.add(lo + 4 * j)
    return sorted(a for a in out if lo <= a < lo + len(code))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--spec", default=os.path.join(ROOT, "tools", "spu_seeds", "ls_overlays.json"))
    ap.add_argument("--dump-dir", default=os.path.join(ROOT, "logs", "dev"))
    ap.add_argument("--bins", default=os.path.join(ROOT, "spu_programs", "lsovl"))
    ap.add_argument("--out", default=os.path.join(ROOT, "port", "spu"))
    args = ap.parse_args()
    spec = json.load(open(args.spec))
    os.makedirs(args.bins, exist_ok=True)
    regs = []
    with tempfile.TemporaryDirectory() as tmp:
        tmp_elf = os.path.join(tmp, "o.elf")
        for ent in spec:
            name, lo, hi = ent["name"], int(ent["lo"], 0), int(ent["hi"], 0)
            binp = os.path.join(args.bins, f"{name}_{lo:05X}.bin")
            if not os.path.exists(binp):
                fw = os.path.join(ROOT, "vfs", "dev_flash", *ent.get("firmware", "-").split("/"))
                if os.path.exists(fw):
                    at = int(ent["offset"], 0)
                    code = open(fw, "rb").read()[at:at + hi - lo]
                    if hashlib.sha256(code).hexdigest() != ent["sha256"]:
                        print(f"  {name}: another firmware version, this code stays interpreted", file=sys.stderr)
                        continue
                else:
                    code = open(os.path.join(args.dump_dir, ent["dump"]), "rb").read()[lo:hi]
                open(binp, "wb").write(code)
            code = open(binp, "rb").read()
            assert len(code) == hi - lo, f"{binp}: size {len(code):#x} != {hi - lo:#x}"
            tag = ent.get("tag", f"lsovl_{name}_{lo:05X}")          # a fixed tag keeps the compiler profile when lo moves
            prefix = tag + "_"
            ex = entries(code, lo, ent.get("entries", []))
            with open(tmp_elf, "wb") as f:
                f.write(wrap(code, base=lo, entry=ex[0] if ex else lo))
            outsub = os.path.join(args.out, tag)
            cmd = [sys.executable, LIFTER, "--auto-functions", tmp_elf, "--base", hex(lo),
                   "--extra-funcs", ",".join(hex(a) for a in ex), "--code-end", hex(hi),
                   "--symbol-prefix", prefix, "-o", outsub,
                   "--source-name", "spu_recomp.c", "--header-name", "spu_recomp.h"]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode:
                print(f"FAIL {tag}\n{r.stderr[-3000:]}", file=sys.stderr)
                continue
            for fn in ("spu_recomp.c", "spu_recomp.h"):
                p = os.path.join(outsub, fn)
                s = open(p).read()
                s = re.sub(r'#include "(\.\./)+runtime/spu/', '#include "', s)
                open(p, "w").write(s)
            last = [l for l in r.stdout.splitlines() if l.strip()]
            print(f"  {tag}: LS 0x{lo:05X}..0x{hi:05X} {len(ex)} seed(s)  {last[-1] if last else ''}")
            regs.append((tag, prefix, lo, code))
    L = ["/* lsovl_register.c -- GENERATED by tools/lift_ls_overlays.py.",
         " * SPU code lifted from local-store dumps (it is streamed in from game data);",
         " * each range registers as a positional overlay matched by its code bytes. */",
         "#include <stdint.h>", "#include <stdio.h>", "#include <stdlib.h>", '#include "spu_overlay_residency.h"', "",
         "extern void spu_begin_image(int image_id);"]
    for tag, prefix, lo, code in regs:
        L.append(f"extern void {prefix}spu_recomp_register(void);")
    L.append("")
    for tag, prefix, lo, code in regs:
        L.append(f"static const uint8_t code_{tag}[{len(code)}] = {{")
        for i in range(0, len(code), 16):
            L.append("    " + ", ".join(f"0x{b:02X}" for b in code[i:i + 16]) + ",")
        L.append("};")
    L += ["", "__attribute__((constructor)) static void ls_overlays_register_ctor(void)", "{",
          '    const char* e = getenv("SPU_LS_OVERLAYS");   /* SPU_LS_OVERLAYS=0: all interpreted */',
          "    if (e && e[0] == '0') return;"]
    for i, (tag, prefix, lo, code) in enumerate(regs):
        img = IMAGE_BASE + i
        L.append(f"    spu_begin_image({img}); {prefix}spu_recomp_register();")
        L.append(f"    if (!spu_overlay_register_positional(0x{lo:05X}u, sizeof code_{tag}, {img}, code_{tag}))")
        L.append(f'        fprintf(stderr, "[lsovl] {tag}: positional overlay not registered\\n");')
    L += ["    spu_begin_image(0);", "}"]
    open(os.path.join(args.out, "lsovl_register.c"), "w").write("\n".join(L) + "\n")
    print(f"{len(regs)} range(s) -> {os.path.join(args.out, 'lsovl_register.c')}")


if __name__ == "__main__":
    main()
