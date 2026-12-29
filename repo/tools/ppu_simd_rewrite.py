#!/usr/bin/env python3
"""Bring an already lifted tree up to today's vector templates, without lifting it again.

    ppu_simd_rewrite.py <recompiled dir> [--dry]

ppu_lifter.py now emits vperm, lvlx, lvrx, vadduwm and vsubuwm as calls into ppu_vmx.h. Older output holds
them as byte loops. This replaces exactly those statements, one for one on the same line; nothing else moves.
"""
import glob
import os
import re
import sys

V = r'&ctx->vr\[(\d+)\]'
LOAD = (r'\{ uint64_t ea = (.+?); uint32_t sh = \(uint32_t\)\(ea & 0xF\); uint8_t\* m = vm_base \+ '
        r'\(uint32_t\)\(ea & ~0xFULL\); uint8_t\* d = \(uint8_t\*\)' + V + r'; ')
WORD = (r'\{ const uint8_t\* a=\(const uint8_t\*\)' + V + r'; const uint8_t\* b=\(const uint8_t\*\)' + V +
        r'; uint8_t d\[16\]; for\(int i=0;i<4;i\+\+\)\{ uint32_t x=0,y=0; for\(int k=0;k<4;k\+\+\)\{ '
        r'x=\(uint32_t\)\(\(x<<8\)\|a\[i\*4\+k\]\); y=\(uint32_t\)\(\(y<<8\)\|b\[i\*4\+k\]\); \} '
        r'uint32_t r=\(uint32_t\)\(x%sy\); for\(int k=0;k<4;k\+\+\) d\[i\*4\+k\]=\(uint8_t\)\(r>>\(8\*\(4-1-k\)\)\); \} '
        r'memcpy\(' + V + r', d, 16\); \}')
RULES = [
    ('lvlx', re.compile(LOAD + r'for \(int i = 0; i < 16; i\+\+\) d\[i\] = \(sh \+ \(uint32_t\)i < 16\) \? m\[sh \+ i\] : 0; \}'),
     r'vmx_lvlx(&ctx->vr[\2], vm_base, (uint32_t)(\1));'),
    ('lvrx', re.compile(LOAD + r'for \(int i = 0; i < 16; i\+\+\) d\[i\] = \(\(uint32_t\)i >= 16u - sh\) \? '
                        r'm\[i - \(int\)\(16u - sh\)\] : 0; \}'),
     r'vmx_lvrx(&ctx->vr[\2], vm_base, (uint32_t)(\1));'),
    ('vperm', re.compile(r'\{ uint8_t\* a = \(uint8_t\*\)' + V + r'; uint8_t\* b = \(uint8_t\*\)' + V +
                         r'; uint8_t\* c = \(uint8_t\*\)' + V + r'; uint8_t\* d = \(uint8_t\*\)' + V +
                         r'; uint8_t tmp\[16\]; for \(int i = 0; i < 16; i\+\+\) \{ uint8_t sel = c\[i\] & 0x1F; '
                         r'tmp\[i\] = \(sel < 16\) \? a\[sel\] : b\[sel - 16\]; \} memcpy\(d, tmp, 16\); \}'),
     r'vmx_vperm(&ctx->vr[\4], &ctx->vr[\1], &ctx->vr[\2], &ctx->vr[\3]);'),
    ('vadduwm', re.compile(WORD % r'\+'), r'vmx_vadduwm(&ctx->vr[\3], &ctx->vr[\1], &ctx->vr[\2]);'),
    ('vsubuwm', re.compile(WORD % '-'), r'vmx_vsubuwm(&ctx->vr[\3], &ctx->vr[\1], &ctx->vr[\2]);'),
]
HINT = re.compile(r'uint8_t sel = c\[i\]|uint32_t sh = |uint32_t x=0,y=0')


def rewrite(line, count=None):
    if not HINT.search(line):
        return line
    for name, pattern, new in RULES:
        line, n = pattern.subn(new, line)
        if count is not None:
            count[name] = count.get(name, 0) + n
    return line


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    dry, count, left, changed = '--dry' in sys.argv, {}, 0, 0
    for path in sorted(glob.glob(os.path.join(sys.argv[1], '*.c')) + glob.glob(os.path.join(sys.argv[1], '*.cpp'))):
        with open(path, encoding='utf-8', newline='') as f:
            old = f.readlines()
        new = [rewrite(l, count) for l in old]
        left += sum(1 for l in new if HINT.search(l))
        if new != old:
            changed += 1
            if not dry:
                with open(path + '.tmp', 'w', encoding='utf-8', newline='') as f:
                    f.writelines(new)
                os.replace(path + '.tmp', path)
    print(f'{changed} files' + (' would change' if dry else ' changed') + ':',
          ', '.join(f'{k} {v}' for k, v in count.items()), f'; {left} loops of these kinds left')


if __name__ == '__main__':
    main()
