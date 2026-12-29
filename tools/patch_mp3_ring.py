#!/usr/bin/env python3
"""A way out of the endless loop in Multistream's MP3 mixing. Idempotent; re-run after every lift of the
SPU images (setup_linux.sh does).

The sound SPU mixes a stream from a ring of three decoded frames (LS 0x15F30..0x160B4): take what the current
frame still has, at most what the mix still needs, go to the next frame, until nothing is needed.
When all three frames are empty the loop takes nothing and never ends: the sound is gone for good and the
SPU spins on at full load. spu_mp3_ring (spu_channels.c) sees a whole round of empty frames and ends the mix there.

Usage: python3 -I tools/patch_mp3_ring.py [port/spu/msngSPURS_MP3]
"""
import sys
from pathlib import Path

root = Path(sys.argv[1] if len(sys.argv) > 1 else "port/spu/msngSPURS_MP3")
src, hdr = root / "spu_recomp.c", root / "spu_recomp.h"
text = src.read_bytes()
nl = b"\r\n" if b"\r\n" in text[:4000] else b"\n"
if b"spu_mp3_ring" in text:
    print("mp3 ring: already patched")
    sys.exit(0)
at = text.index(b"void msngSPURS_MP3_spu_func_000160AC(spu_context* ctx) {")
line = b"ctx->gpr[93] = spu_sf(ctx->gpr[15], ctx->gpr[93]);"
i = text.index(line, at)
if i > text.index(b"\n}", at):
    sys.exit("mp3 ring: 0x160AC does not look as expected")
i += len(line)
src.write_bytes(text[:i] + nl + b"        spu_mp3_ring(ctx);" + text[i:])
h = hdr.read_bytes()
j = h.index(b"void msngSPURS_MP3_spu_func_")
hdr.write_bytes(h[:j] + b"void spu_mp3_ring(spu_context* ctx);   /* tools/patch_mp3_ring.py */" + nl + h[j:])
print("mp3 ring: patched")
