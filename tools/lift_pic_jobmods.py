#!/usr/bin/env python3
"""
Lift MotorStorm's position-independent WWS job modules where the job manager
actually puts them.

Most job modules are linked for the code buffer at LS 0x4000 (header +0x28 =
0x4000) and lift_jobmods.py --engine-elf handles them. Ten carry base 0 there:
they are position independent and a job loads them at whatever LS address its
buffer layout gives -- in a race three of them sit at 0x8000, beside the host
module at 0x4000 -- and reaches their code only through pointers it computes
at run time. Lifted at 0x4000 those addresses never match, so every one of
those jobs ran in the SPU interpreter.

For each (module, LS address) in tools/spu_seeds/jobmod_positions.json this
lifts the module at that address and registers it as a positional overlay
(matched by its code bytes when a dispatch misses inside its span), like the
Multistream DSP plugins (tools/lift_dsp_plugins.py). Placements come from a
run with SPU_LOG_MODULE_LOAD=1 ([spu-module-load] lines).

Function entries: the header's entry and +0x30, every instruction after a
`bi $lr`, and the per-module offsets in tools/spu_seeds/picjob_seeds.json.
The code ends after the last `bi $lr`, or later where a function that leaves
by a branch to a shared epilogue comes last: as far as direct branches from the
entries reach (data follows the code in these images).

Usage: python3 tools/lift_pic_jobmods.py   (writes port/spu/picjob_*/ and
       port/spu/picjobs_register.c)
"""
import argparse, hashlib, json, os, re, struct, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "repo", "tools"))
import lift_jobmods as lj  # noqa: E402

IMAGE_BASE = 320   # clear of jobmods (200+) and the DSP plugins (300+)


def pic_modules(elf):
    out = {}
    for ea, raw in lj.find_engine_modules(elf):
        if struct.unpack_from(">I", raw, 0x28)[0] != 0:
            continue
        entry_off = struct.unpack_from(">I", raw, 0x10)[0]
        name = f"{hashlib.sha1(raw).hexdigest()[:12]}"
        out.setdefault(name, (raw, entry_off, []))[2].append(ea)
    return out


def code_end_off(raw):
    words = [struct.unpack_from(">I", raw, i)[0] for i in range(0, len(raw) - 3, 4)]
    last = max((i for i, w in enumerate(words) if w == 0x35000000), default=None)
    return (last + 1) * 4 if last is not None else len(raw)


def reach_off(raw, starts):
    """First offset past everything that direct branches and fall-through reach from the starts."""
    words = [struct.unpack_from(">I", raw, i)[0] for i in range(0, len(raw) - 3, 4)]
    seen, todo = set(), [s // 4 for s in starts]
    while todo:
        i = todo.pop()
        while 0 <= i < len(words) and i not in seen:
            seen.add(i)
            w = words[i]
            rel = ((w >> 7) & 0xFFFF ^ 0x8000) - 0x8000
            if w >> 23 == 0x064:                                    # br
                i += rel
                continue
            if w >> 23 in (0x066, 0x040, 0x042, 0x044, 0x046):      # brsl, brz, brnz, brhz, brhnz
                todo.append(i + rel)
            if w >> 21 in (0x1A8, 0x000):                           # bi, stop
                break
            i += 1
    return (max(seen) + 1) * 4 if seen else 0


def entries(raw, base, end_off, seed_offsets):
    out = {base + 0x30, base + struct.unpack_from(">I", raw, 0x10)[0]}
    words = [struct.unpack_from(">I", raw, i)[0] for i in range(0x30, end_off, 4)]
    for i, w in enumerate(words):
        if w == 0x35000000:
            j = i + 1
            while j < len(words) and words[j] in (0x40200000, 0x00200000):
                j += 1
            if j < len(words):
                out.add(base + 0x30 + 4 * j)
    for o in seed_offsets:
        o = int(o, 0) & ~3
        if 0x30 <= o < end_off:
            out.add(base + o)
    return sorted(a for a in out if base + 0x30 <= a < base + end_off)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine-elf", default=os.path.join(ROOT, "elf", "EBOOT.elf"))
    ap.add_argument("--positions", default=os.path.join(ROOT, "tools", "spu_seeds", "jobmod_positions.json"))
    ap.add_argument("--seeds", default=os.path.join(ROOT, "tools", "spu_seeds", "picjob_seeds.json"))
    ap.add_argument("--out", default=os.path.join(ROOT, "port", "spu"))
    args = ap.parse_args()
    mods = pic_modules(open(args.engine_elf, "rb").read())
    pos = json.load(open(args.positions))
    seeds = json.load(open(args.seeds)) if os.path.exists(args.seeds) else {}
    by_ea = {hex(ea): name for name, (raw, eo, eas) in mods.items() for ea in eas}
    regs = []
    with tempfile.TemporaryDirectory() as tmp:
        tmp_elf = os.path.join(tmp, "m.elf")
        for key in sorted(pos):
            name = by_ea.get(hex(int(key, 16))) if key.startswith("0x") else key
            if name not in mods:
                print(f"  ? {key}: no base-0 module there", file=sys.stderr)
                continue
            raw, entry_off, eas = mods[name]
            old_off = code_end_off(raw)
            starts = [a for a in entries(raw, 0, len(raw), seeds.get(name, [])) if a <= old_off]
            end_off = max(old_off, reach_off(raw, starts + [int(o, 0) for o in seeds.get(name, [])]))
            if end_off != old_off:
                print(f"  {name}: code to 0x{end_off:X}, not 0x{old_off:X}")
            for lsa_s in pos[key]:
                base = int(lsa_s, 0)
                if base + len(raw) > 0x40000:
                    continue
                tag = f"picjob_{name}_{base:05X}"
                ex = entries(raw, base, end_off, seeds.get(name, []))
                lj.EXTRA_FUNCS[:] = []
                lj.MODULE_SEEDS[tag] = [hex(a) for a in ex]
                m = lj.lift_module(raw, tag, tmp, tmp_elf, False, base + end_off, base=base)
                if not m:
                    continue
                dst = os.path.join(args.out, tag)
                os.makedirs(dst, exist_ok=True)
                for fn in ("spu_recomp.c", "spu_recomp.h"):
                    s = open(os.path.join(tmp, tag, fn)).read()
                    s = re.sub(r'#include "(\.\./)+runtime/spu/', '#include "', s)
                    open(os.path.join(dst, fn), "w").write(s)
                regs.append((tag, m["prefix"], base, raw[0x30:end_off]))
    L = ["/* picjobs_register.c -- GENERATED by tools/lift_pic_jobmods.py.",
         " * Position-independent WWS job modules lifted at the LS addresses jobs load",
         " * them to; each registers as a positional overlay matched by its code bytes. */",
         "#include <stdint.h>", "#include <stdio.h>", '#include "spu_overlay_residency.h"', "",
         "extern void spu_begin_image(int image_id);"]
    for tag, prefix, base, code in regs:
        L.append(f"extern void {prefix}spu_recomp_register(void);")
    L.append("")
    for tag, prefix, base, code in regs:
        L.append(f"static const uint8_t code_{tag}[{len(code)}] = {{")
        for i in range(0, len(code), 16):
            L.append("    " + ", ".join(f"0x{b:02X}" for b in code[i:i + 16]) + ",")
        L.append("};")
    L += ["", "__attribute__((constructor)) static void picjobs_register_ctor(void)", "{"]
    for i, (tag, prefix, base, code) in enumerate(regs):
        img = IMAGE_BASE + i
        L.append(f"    spu_begin_image({img}); {prefix}spu_recomp_register();")
        L.append(f"    if (!spu_overlay_register_positional(0x{base + 0x30:05X}u, sizeof code_{tag}, {img}, code_{tag}))")
        L.append(f'        fprintf(stderr, "[picjob] {tag}: positional overlay not registered\\n");')
    L += ["    spu_begin_image(0);", "}"]
    open(os.path.join(args.out, "picjobs_register.c"), "w").write("\n".join(L) + "\n")
    print(f"{len(regs)} placement(s) -> {os.path.join(args.out, 'picjobs_register.c')}")


if __name__ == "__main__":
    main()
