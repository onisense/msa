#!/usr/bin/env python3
"""
Merge a runtime record of SPU interpreter entries (SPU_INTERP_ENTRIES=<file>)
into tools/spu_seeds/jobmod_seeds.json, the per-module extra function entries
lift_jobmods.py --seeds takes.

An entry line looks like "entry img=3 res=227 lsa=0x176F8 n=626829": the
interpreter was entered at LS 0x176F8 while job module image 227 was resident
in the code buffer at 0x4000. The image id is mapped back to the module name
through port/spu/jobmods_register.c, and the address is kept if it lies inside
that module's image. Re-lift afterwards:

  python3 repo/tools/lift_jobmods.py --engine-elf elf/EBOOT.elf --out port/spu_jobs \\
      --symbol-prefix msjob --register port/spu_jobs/jobmods_register.c \\
      --seeds tools/spu_seeds/jobmod_seeds.json

Usage: python3 tools/update_jobmod_seeds.py ENTRIES_FILE [ENTRIES_FILE ...]
"""
import json, os, re, sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SEEDS = os.path.join(ROOT, "tools", "spu_seeds", "jobmod_seeds.json")
REG = os.path.join(ROOT, "port", "spu", "jobmods_register.c")
MANIFEST = os.path.join(ROOT, "tools", "spu_seeds", "jobmods_manifest.json")


def main():
    reg = open(REG).read()
    names = {int(m.group(1)): m.group(2) for m in
             re.finditer(r"spu_begin_image\((\d+)\); (jobmod_\w+?)_spu_recomp_register", reg)}
    sizes = {}
    if os.path.exists(MANIFEST):
        sizes = {m["name"]: m["size"] for m in json.load(open(MANIFEST))}
    seeds = json.load(open(SEEDS)) if os.path.exists(SEEDS) else {}
    seeds = {k: set(int(a, 0) for a in v) for k, v in seeds.items()}
    added = 0
    for path in sys.argv[1:]:
        for line in open(path):
            m = re.match(r"(?:entry )?img=(-?\d+) res=(\d+) lsa=0x([0-9A-Fa-f]+) n=(\d+)", line)
            if not m:
                continue
            res, lsa = int(m[2]), int(m[3], 16)
            name = names.get(res)
            if not name or lsa < 0x4030 or lsa >= 0x4000 + sizes.get(name, 0x3C000):
                continue
            s = seeds.setdefault(name, set())
            if lsa not in s:
                s.add(lsa)
                added += 1
    json.dump({k: [hex(a) for a in sorted(v)] for k, v in sorted(seeds.items())},
              open(SEEDS, "w"), indent=1)
    print(f"{added} new seed(s); {sum(len(v) for v in seeds.values())} in {len(seeds)} module(s)")


if __name__ == "__main__":
    main()
