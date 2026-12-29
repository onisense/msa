#!/usr/bin/env python3
"""Glyphs of the text window (port/osk_font.h) from Noto Sans (SIL OFL 1.1): Latin and Cyrillic, 4 bits a
pixel, twice the size they have on a 1080p screen."""
import sys
from PIL import Image, ImageDraw, ImageFont

D = "/usr/share/fonts/noto/NotoSans-%s.ttf"
ASCII = "".join(map(chr, range(32, 127)))
CYR = "ЁёЄєІіЇїҐґ" + "".join(map(chr, range(0x410, 0x450)))
LATIN1 = "".join(map(chr, list(range(0xA1, 0xAD)) + list(range(0xAE, 0x100))))
FONTS = (("key", "Medium", 52, ASCII + CYR + LATIN1), ("small", "Regular", 36, ASCII + CYR + "—«»"))
out = ["/* Made by tools/dev/make_osk_font.py from Noto Sans, SIL Open Font License 1.1. Do not edit. */", "#pragma once", "#include <stdint.h>",
       "typedef struct { uint16_t ch; uint8_t w, h, adv; int8_t x, y; uint32_t at; } osk_glyph;"]
for name, style, size, chars in FONTS:
    f = ImageFont.truetype(D % style, size); asc = f.getmetrics()[0]
    glyphs, data = [], bytearray()
    for c in sorted(set(chars)):
        x0, y0, x1, y1 = f.getbbox(c)
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        assert w < 256 and h < 256 and -128 <= y0 - asc < 128 and -128 <= x0 < 128
        glyphs.append("{%d,%d,%d,%d,%d,%d,%du}" % (ord(c), w, h, round(f.getlength(c)), x0, y0 - asc, len(data)))
        if w and h:
            im = Image.new("L", (w + w % 2, h))
            ImageDraw.Draw(im).text((-x0, -y0), c, font=f, fill=255)
            px = [min(15, (v + 8) // 17) for v in im.tobytes()]
            data += bytes(px[i] << 4 | px[i + 1] for i in range(0, len(px), 2))
    out.append("static const osk_glyph osk_%s[] = {%s};" % (name, ",".join(glyphs)))
    out.append("static const uint8_t osk_%s_px[] = {" % name)
    out += ["".join("%d," % b for b in data[i:i + 64]) for i in range(0, len(data), 64)]
    out.append("};")
open(sys.argv[1], "w").write("\n".join(out) + "\n")
