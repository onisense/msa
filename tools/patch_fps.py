#!/usr/bin/env python3
"""Put the switches of MotorStorm Apocalypse 01.06's RPCS3 game patches into the generated PPU source.
Idempotent; re-run after every PPU lift (setup_linux.sh does).

The addresses are those of RPCS3's community patches for BCUS98242 01.06 by "illusion"
(https://rpcs3.net/compatibility?patch). The game asks its frame timer for two vblanks a
frame in a race (30 fps) and steps by that nominal time, not by the clock. Each edit below
tests a variable of port/game_fixes.cpp at run time, so one build has both behaviours:

  5BBDE4  the target interval is not stored                 MSA_UNLOCK_FPS=0 restores
  5BC2AC  the frame timer steps by measured time            (the same switch)
  469E90  dynamic resolution scaling                        MSA_DYNAMIC_RES=1 restores
  469EC4  motion blur                                       MSA_MOTION_BLUR=0 turns it off
  469F9C  SSAO                                              MSA_SSAO=0 turns it off
  44CCB4  MLAA (EDGE post effects, SPU)                     MSA_MLAA=0 turns it off

Usage: python3 -I tools/patch_fps.py [recompiled_dir]
"""
import re
import sys
from pathlib import Path

DECL = 'extern "C" int g_msa_unlock_fps, g_msa_no_dynres, g_msa_no_blur, g_msa_no_ssao, g_msa_no_mlaa;   /* tools/patch_fps.py */\n'
# function, statement of the lift, what replaces it
EDITS = [
    ("005BBDC0", "        vm_write32(ctx->gpr[31] + 0x18, ctx->gpr[4]);\n",
     "        if (!g_msa_unlock_fps) vm_write32(ctx->gpr[31] + 0x18, ctx->gpr[4]);\n"),
    ("005BC24C", "        ctx->gpr[4] = vm_read32(ctx->gpr[3] + 0x1C);\n",
     "        ctx->gpr[4] = g_msa_unlock_fps ? 1 : vm_read32(ctx->gpr[3] + 0x1C);\n"),
    ("00469E88", "        ctx->gpr[3] = vm_read8(ctx->gpr[3] + 0x8);\n",
     "        ctx->gpr[3] = g_msa_no_dynres ? 0 : vm_read8(ctx->gpr[3] + 0x8);\n"),
    ("00469EC0", "        ctx->gpr[3] = vm_read8(ctx->gpr[3] + 0x1C);\n",
     "        ctx->gpr[3] = g_msa_no_blur ? 0 : vm_read8(ctx->gpr[3] + 0x1C);\n"),
    ("00469F98", "        ctx->gpr[3] = vm_read8(ctx->gpr[3] + 0x56);\n",
     "        ctx->gpr[3] = g_msa_no_ssao ? 0 : vm_read8(ctx->gpr[3] + 0x56);\n"),
    (None, "        ctx->gpr[4] = vm_read8(ctx->gpr[3] + -0x593C);\n",       # 0044CCB4
     "        ctx->gpr[4] = g_msa_no_mlaa ? 0 : vm_read8(ctx->gpr[3] + -0x593C);\n"),
]


def main():
    root = Path(sys.argv[1] if len(sys.argv) > 1 else "recompiled")
    done = already = 0
    files = {f: None for f in sorted(root.glob("ppu_recomp_*.cpp"))}
    for name, old, new in EDITS:
        for f in files:
            if files[f] is None:
                files[f] = f.read_text(encoding="latin-1")
            t = files[f]
            lo, hi = 0, len(t)
            if name:
                lo = t.find(f"\nvoid func_{name}(PPU_CTX ctx) {{")
                if lo < 0:
                    continue
                hi = t.index("\n}\n", lo)
            if new in t[lo:hi]:
                already += 1
                break
            n = t.count(old, lo, hi)
            if not n:
                continue
            if n != 1:
                sys.exit(f"patch_fps: {name or 'MLAA'}: {n} candidates in {f.name}")
            i = t.index(old, lo, hi)
            t = t[:i] + new + t[i + len(old):]
            if DECL not in t:
                j = t.index("\nvoid func_")
                k = t.rfind("\n", 0, j) + 1
                t = t[:k] + DECL + t[k:]
            files[f] = t
            f.write_text(t, encoding="latin-1")
            done += 1
            break
        else:
            sys.exit(f"patch_fps: {name or 'MLAA'}: not found (another game version?)")
    print(f"patch_fps: {done} edits, {already} already there")


if __name__ == "__main__":
    main()
