#!/usr/bin/env python3
"""
Lift MotorStorm's Havok SPU tasks (hka animation, four hkp physics tasks).

They are SPURS taskset tasks embedded in EBOOT like edgepost_mlaa or
msngSPURS_MP3, but tools/extract_spu_images.py skipped them (several
executable PT_LOADs, which build_spu_workloads.py did not handle). With no
lift, every physics and animation task of a race ran in the SPU interpreter:
the largest share of SPU time in a race profile.

The lifter's --auto-functions already spans every executable PT_LOAD (gaps
zeroed), so each task lifts as one image. Registration mirrors the existing
tasks in pm_register.c: the main executable PT_LOAD becomes a verified overlay
region keyed by (ELF EA + p_offset, p_vaddr) and the ELF EA is mapped to the
image for tasks resumed from a context save (spu_taskset_register_task_elf).

Usage: python3 tools/lift_havok_tasks.py [--jobs N]
       (writes spu_programs/havok/*.elf, port/spu/havok_*/ and port/spu/havok_register.c)
"""
import argparse, os, re, struct, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "repo", "tools"))
import lift_jobmods as lj  # noqa: E402

LIFTER = os.path.join(ROOT, "tools", "spu_lifter_ret.py")
IMAGE_BASE = 340   # clear of jobmods (200+), DSP plugins (300+), PIC jobmods (320+)
EBOOT = os.path.join(ROOT, "elf", "EBOOT.elf")


def elf_size(d):
    phoff = struct.unpack_from(">I", d, 28)[0]
    phes, phnum = struct.unpack_from(">HH", d, 42)
    shoff = struct.unpack_from(">I", d, 32)[0]
    shes, shn = struct.unpack_from(">HH", d, 46)
    end = phoff + phes * phnum
    for k in range(phnum):
        off, fs = struct.unpack_from(">I", d, phoff + k * phes + 4)[0], struct.unpack_from(">I", d, phoff + k * phes + 16)[0]
        end = max(end, off + fs)
    return max(end, shoff + shes * shn) if shoff else end


def spu_name(d):
    shoff = struct.unpack_from(">I", d, 32)[0]
    shes, shn, shstr = struct.unpack_from(">HHH", d, 46)
    if not shoff:
        return ""
    secs = [struct.unpack_from(">10I", d, shoff + i * shes) for i in range(shn)]
    so = secs[shstr][4]
    for s in secs:
        if d[so + s[0]:d.index(b"\0", so + s[0])] == b".note.spu_name":
            return d[s[4] + 20:s[4] + s[5]].split(b"\0")[0].decode(errors="replace")
    return ""


def havok_elfs():
    elf = open(EBOOT, "rb").read()
    out = []
    for va, blob in lj.elf_load_segments(elf):
        blob = bytes(blob)
        pos = -1
        while True:
            pos = blob.find(b"\x7fELF\x01\x02\x01", pos + 1)
            if pos < 0:
                break
            if struct.unpack_from(">H", blob, pos + 18)[0] != 0x17:
                continue
            d = blob[pos:pos + 0x40000]
            d = d[:elf_size(d)]
            nm = spu_name(d)
            m = re.search(r"/release/(hk[a-z]+)", nm)
            if m:
                out.append((va + pos, m.group(1), d))
    return out


def exec_segments(d):
    phoff = struct.unpack_from(">I", d, 28)[0]
    phes, phnum = struct.unpack_from(">HH", d, 42)
    for k in range(phnum):
        t, off, va, pa, fs, ms, fl = struct.unpack_from(">7I", d, phoff + k * phes)
        if t == 1 and fl & 1 and fs:
            yield off, va, fs


def lift(item):
    ea, kind, d, elf_path, outdir, prefix = item
    cmd = [sys.executable, LIFTER, elf_path, "--auto-functions", elf_path,
           "--symbol-prefix", prefix, "-o", outdir]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        return item, False, r.stderr[-3000:]
    for fn in ("spu_recomp.c", "spu_recomp.h"):
        p = os.path.join(outdir, fn)
        s = open(p).read()
        s = re.sub(r'#include "(\.\./)+runtime/spu/', '#include "', s)
        open(p, "w").write(s)
    last = [l for l in r.stdout.splitlines() if l.strip()]
    return item, True, last[-1] if last else ""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--jobs", type=int, default=5)
    ap.add_argument("--out", default=os.path.join(ROOT, "port", "spu"))
    ap.add_argument("--register-only", action="store_true",
                    help="only rewrite havok_register.c (the lifted images under --out already exist)")
    args = ap.parse_args()
    elfdir = os.path.join(ROOT, "spu_programs", "havok")
    os.makedirs(elfdir, exist_ok=True)
    items = []
    for ea, kind, d in havok_elfs():
        name = f"havok_{kind}_{ea:08X}"
        p = os.path.join(elfdir, name + ".elf")
        open(p, "wb").write(d)
        outdir = os.path.join(args.out, name)
        os.makedirs(outdir, exist_ok=True)
        items.append((ea, kind, d, p, outdir, name + "_"))
    ok = []
    if args.register_only:
        ok = [it for it in items if os.path.exists(os.path.join(it[4], "spu_recomp.c"))]
    else:
        with ThreadPoolExecutor(args.jobs) as ex:
            for item, good, msg in ex.map(lift, items):
                print(f"  {os.path.basename(item[4])}: {'ok' if good else 'FAIL'} {msg}")
                if good:
                    ok.append(item)
    ok.sort()
    L = ["/* havok_register.c -- GENERATED by tools/lift_havok_tasks.py.",
         " * Havok SPU tasks (hka/hkp) embedded in EBOOT: each executable PT_LOAD is a",
         " * verified overlay region; the ELF EA maps a resumed task to its image. */",
         "#include <stdint.h>", "#include <stdio.h>", '#include "spu_overlay_residency.h"', "",
         "extern void spu_begin_image(int image_id);",
         "extern void spu_taskset_register_task_elf(uint32_t elf_ea, int image_id, int policy_image_id);"]
    for ea, kind, d, p, outdir, prefix in ok:
        L.append(f"extern void {prefix}spu_recomp_register(void);")
    L.append("")
    for ea, kind, d, p, outdir, prefix in ok:
        for k, (off, va, fs) in enumerate(list(exec_segments(d))[:1]):
            L.append(f"static const uint8_t {prefix}seg{k}[0x{fs:X}] = {{")
            for j in range(0, fs, 16):
                L.append("    " + ", ".join(f"0x{b:02X}" for b in d[off + j:off + min(j + 16, fs)]) + ",")
            L.append("};")
    L += ["", "#include <stdlib.h>",
          "__attribute__((constructor)) static void havok_tasks_register_ctor(void)", "{", "    int n = 0;",
          "    /* HAVOK_LIFT=<mask>: bit i registers task i (default all; 0 = all interpreted). */",
          '    const char* e = getenv("HAVOK_LIFT"); const unsigned long mask = e ? strtoul(e, 0, 0) : ~0ul;']
    for i, (ea, kind, d, p, outdir, prefix) in enumerate(ok):
        img = IMAGE_BASE + i
        L.append(f"    if (mask & (1ul << {i})) {{")
        L.append(f"    spu_begin_image({img}); {prefix}spu_recomp_register();")
        # Only the main .text: .text_init (high in LS, run once at task start)
        # would hold one of the four resident-code slots until a GET lands on
        # it, and the slots ran out. Its functions still dispatch through the
        # resident task (spu_task_code_at checks the bytes).
        for k, (off, va, fs) in enumerate(list(exec_segments(d))[:1]):
            L.append(f"    {{ spu_overlay_code_segment seg = {{ 0x{va:X}, 0x{fs:X}, {prefix}seg{k} }};")
            L.append(f"      n += spu_overlay_register_verified_region(0x{ea + off:08X}u, 0x{va:X}u, 0x{fs:X}u, {img}, &seg, 1); }}")
        L.append(f"    spu_taskset_register_task_elf(0x{ea:08X}u, {img}, 0);")
        L.append("    }")
    L += ["    spu_begin_image(0);",
          f'    fprintf(stderr, "[havok] %d Havok task overlay region(s) registered\\n", n);', "}"]
    open(os.path.join(args.out, "havok_register.c"), "w").write("\n".join(L) + "\n")
    print(f"{len(ok)} task(s) -> {os.path.join(args.out, 'havok_register.c')}")


if __name__ == "__main__":
    main()
