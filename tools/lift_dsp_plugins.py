#!/usr/bin/env python3
"""
Lift MotorStorm's multistream DSP plugins at the local-store addresses the
audio mixer actually loads them to, and generate their registration TU.

The mixer packs the DSP plugins of an effect chain back to back (each at the
previous one's end, rounded up to 0x80) into one buffer and streams it into LS
0x37000 as a single 0x3000-byte GET from the heap. The plugins are position
independent, so the lifts in port/spu/mstream_dsp_* (linked at 0x80) never
match the addresses the code runs at, and every DSP callback ran in the SPU
interpreter -- most of all interpreted SPU time in a race.

A plugin is lifted once per load address listed in tools/spu_seeds/dsp_positions.json
({"mstream_dsp_filter": ["0x39800"], ...}) and registered with
spu_overlay_register_positional(): the first dispatch miss inside the span
compares local store against the plugin's code bytes and, if they match,
makes the lift resident until the next GET into the span.

Usage: python3 tools/lift_dsp_plugins.py [--positions JSON] [--out port/spu]
"""
import argparse, json, os, struct, subprocess, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "repo", "tools"))
from wrap_spu_elf import wrap  # noqa: E402

LIFTER = os.path.join(ROOT, "repo", "tools", "spu_lifter.py")
IMAGE_BASE = 300   # clear of jobmods (200+) and the fingerprinted images


def exec_segment(path):
    d = open(path, "rb").read()
    entry = struct.unpack(">I", d[24:28])[0]
    phoff = struct.unpack(">I", d[28:32])[0]
    phes, phnum = struct.unpack(">HH", d[42:46])
    for i in range(phnum):
        t, off, va, pa, fs, ms, fl = struct.unpack(">7I", d[phoff + i * phes:phoff + i * phes + 28])
        if t == 1 and fl & 1:
            return va, d[off:off + fs], entry
    sys.exit(f"{path}: no executable PT_LOAD")


def plugin_entries(seg, lsa, seed_offsets):
    """Function entries --auto-functions cannot see: the mixer calls a plugin's
    exports through pointers (its .text start, LS +0x10, among them), so every
    instruction that follows a `bi $lr` (past nop/lnop padding) starts a
    function, plus the offsets recorded at run time. Extra entries only add
    boundaries, so a wrong guess costs nothing but a split."""
    out = {lsa + 0x10}
    words = [struct.unpack_from(">I", seg, i)[0] for i in range(0, len(seg) - 3, 4)]
    for i, w in enumerate(words):
        if w == 0x35000000:                       # bi $0
            j = i + 1
            while j < len(words) and words[j] in (0x40200000, 0x00200000):
                j += 1
            if j < len(words) and words[j] != 0:
                out.add(lsa + 4 * j)
    for o in seed_offsets:
        o = int(o, 0)
        if 0x10 <= o < len(seg):
            out.add(lsa + (o & ~3))
    return sorted(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--positions", default=os.path.join(ROOT, "tools", "spu_seeds", "dsp_positions.json"))
    ap.add_argument("--images", default=os.path.join(ROOT, "spu_programs", "images"))
    ap.add_argument("--out", default=os.path.join(ROOT, "port", "spu"))
    ap.add_argument("--seeds", default=os.path.join(ROOT, "tools", "spu_seeds", "dsp_seeds.json"),
                    help="per-plugin entry offsets (relative to the load address) seen at run time")
    args = ap.parse_args()
    pos = json.load(open(args.positions))
    seeds = json.load(open(args.seeds)) if os.path.exists(args.seeds) else {}
    regs = []
    with tempfile.TemporaryDirectory() as tmp:
        tmp_elf = os.path.join(tmp, "p.elf")
        for plug in sorted(pos):
            va, seg, entry = exec_segment(os.path.join(args.images, plug + ".elf"))
            for lsa_s in pos[plug]:
                lsa = int(lsa_s, 0)
                name = f"dsp_{plug[len('mstream_dsp_'):]}_{lsa:05X}"
                prefix = name + "_"
                outsub = os.path.join(args.out, name)
                with open(tmp_elf, "wb") as f:
                    f.write(wrap(seg, base=lsa, entry=lsa + (entry - va)))
                extra = plugin_entries(seg, lsa, seeds.get(plug, []))
                cmd = [sys.executable, LIFTER, "--auto-functions", tmp_elf, "--base", hex(lsa),
                       "--extra-funcs", ",".join(hex(a) for a in extra),
                       "--symbol-prefix", prefix, "-o", outsub,
                       "--source-name", "spu_recomp.c", "--header-name", "spu_recomp.h"]
                r = subprocess.run(cmd, capture_output=True, text=True)
                if r.returncode:
                    print(f"FAIL {name}\n{r.stderr}", file=sys.stderr)
                    continue
                for fn in ("spu_recomp.c", "spu_recomp.h"):
                    p = os.path.join(outsub, fn)
                    s = open(p).read()
                    import re
                    s = re.sub(r'#include "(\.\./)+runtime/spu/', '#include "', s)
                    open(p, "w").write(s)
                funcs = sum(1 for l in r.stdout.splitlines() if l.strip().endswith("function(s) lifted"))
                print(f"  {name}: LS 0x{lsa:05X}..0x{lsa + len(seg):05X}  {r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ''}")
                regs.append((name, prefix, lsa, seg))
    L = ["/* dsp_register.c -- GENERATED by tools/lift_dsp_plugins.py.",
         " * Multistream DSP plugins lifted at the LS addresses the audio mixer loads them",
         " * to; each registers as a positional overlay matched by its code bytes. */",
         "#include <stdint.h>", "#include <stdio.h>", '#include "spu_overlay_residency.h"', "",
         "extern void spu_begin_image(int image_id);"]
    for name, prefix, lsa, seg in regs:
        L.append(f"extern void {prefix}spu_recomp_register(void);")
    L.append("")
    for name, prefix, lsa, seg in regs:
        L.append(f"static const uint8_t code_{name}[{len(seg)}] = {{")
        for i in range(0, len(seg), 16):
            L.append("    " + ", ".join(f"0x{b:02X}" for b in seg[i:i + 16]) + ",")
        L.append("};")
    L.append("")
    L.append("static void dsp_plugins_register_all(void)")
    L.append("{")
    for i, (name, prefix, lsa, seg) in enumerate(regs):
        img = IMAGE_BASE + i
        L.append(f"    spu_begin_image({img}); {prefix}spu_recomp_register();")
        L.append(f"    if (!spu_overlay_register_positional(0x{lsa:05X}u, sizeof code_{name}, {img}, code_{name}))")
        L.append(f'        fprintf(stderr, "[dsp] {name}: positional overlay not registered\\n");')
    L.append("    spu_begin_image(0);")
    L.append("}")
    L.append("")
    L.append("__attribute__((constructor)) static void dsp_plugins_register_ctor(void)")
    L.append("{")
    L.append("    dsp_plugins_register_all();")
    L.append("}")
    open(os.path.join(args.out, "dsp_register.c"), "w").write("\n".join(L) + "\n")
    print(f"{len(regs)} plugin placement(s) -> {os.path.join(args.out, 'dsp_register.c')}")


if __name__ == "__main__":
    main()
