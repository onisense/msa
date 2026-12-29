#!/usr/bin/env python3
"""Glyphs of the performance panel (repo/libs/video/rsx_vk_bench_font.h) from Noto Sans (SIL OFL 1.1).
Only the characters the panel uses, 4 bits a pixel, twice the size of a 1080p panel."""
import sys
from PIL import Image, ImageDraw, ImageFont

D = "/usr/share/fonts/noto/NotoSans-%s.ttf"
TEXT = " 0123456789.,:%×()≥−-/MotrmwlSaApclyspefFGPUCNмсИграРендеСтбызминутуяйтповкцжлщхчюьъэфшёЗТА"
FONTS = (("big", "Bold", 92, "0123456789-"), ("mid", "Bold", 38, "0123456789-.%"), ("text", "Regular", 25, "".join(sorted(set(TEXT)))))
out = ["/* Made by tools/dev/make_bench_font.py from Noto Sans, SIL Open Font License 1.1. Do not edit. */", "#pragma once", "#include <stdint.h>",
       "typedef struct { uint16_t ch; uint8_t w, h, adv; int8_t x, y; uint32_t at; } rsx_bench_glyph;"]
for name, style, size, chars in FONTS:
    f = ImageFont.truetype(D % style, size); asc = f.getmetrics()[0]
    glyphs, data = [], bytearray()
    digit = round(max(f.getlength(c) for c in "0123456789"))
    for c in chars:
        x0, y0, x1, y1 = f.getbbox(c)
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        adv = digit if c.isdigit() else round(f.getlength(c))
        if c.isdigit():
            x0 += (digit - round(f.getlength(c))) // 2
        glyphs.append("{%d,%d,%d,%d,%d,%d,%du}" % (ord(c), w, h, adv, x0, y0 - asc, len(data)))
        if w and h:
            im = Image.new("L", (w + w % 2, h))
            bx = f.getbbox(c)
            ImageDraw.Draw(im).text((-bx[0], -bx[1]), c, font=f, fill=255)
            px = [min(15, (v + 8) // 17) for v in im.tobytes()]
            data += bytes(px[i] << 4 | px[i + 1] for i in range(0, len(px), 2))
    out.append("static const rsx_bench_glyph rsx_bench_%s[] = {%s};" % (name, ",".join(glyphs)))
    out.append("static const uint8_t rsx_bench_%s_px[] = {" % name)
    out += ["".join("%d," % b for b in data[i:i + 64]) for i in range(0, len(data), 64)]
    out.append("};")
open(sys.argv[1], "w").write("\n".join(out) + "\n")
