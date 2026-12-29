#!/usr/bin/env python3
"""ppu_flags.py -- keep the condition register and the carry of lifted PPU code in locals.

ppu_lifter.py writes every compare and every carrying add the way the instruction is defined: it reads ctx->cr
or ctx->xer, replaces a few bits and stores the word back. Nearly all of those bits are used by the next branch
or by nobody, but a store to the context has to be made for whoever might look at it later -- a callee, the
caller -- so the host compiler computes and keeps them all. The PowerPC ABI says that nobody does look: cr0, cr1,
cr5-cr7 and the carry are dead across a call and at a return, and a callee puts cr2-cr4 back.

This pass runs over the whole output of the lifter. It first checks the claim for the title at hand, bit by bit
and over every path of every function: which bits a function reads before it has written them (its entry set;
the pieces of a split function hand each other flags that way), and which it reads after a call. Then it
rewrites each function to use one local per condition bit (_cb0 .. _cb31) and one for the carry (_xer):

  * a function loads the bits of its entry set from ctx->cr at its start;
  * a jump to another piece (g_trampoline_fn) stores the bits in the entry set of the piece first;
  * nothing is stored for a call or a return, and nothing is loaded after a call.

Refused, with nothing written: a statement on ctx->cr or ctx->xer the pass does not know; a write of the summary
overflow bit or any other read or write of XER (none can be kept in a local); a carry that crosses a boundary.
A function that reads a volatile bit after a call sees what it had before the call instead of what the callee
left; both are garbage to the ABI (mfcr reads all 32 bits to use one). --report lists them.

  python3 repo/tools/ppu_flags.py recompiled [--out DIR] [--report]

Running it over its own output changes nothing. Test: repo/tools/test_ppu_passes.py
"""
import argparse
import collections
import glob
import os
import re
import sys

ALL = 0xFFFFFFFF
CA = 1 << 32
VOLATILE = 0xFF000FFF | CA          # cr0 cr1 cr5 cr6 cr7, carry
FN = re.compile(r'^void func_([0-9A-F]+)\(PPU_CTX ctx\) \{')
TRAMP = re.compile(r'g_trampoline_fn = \(void\(\*\)\(void\*\)\)func_([0-9A-F]+)')
CALL = re.compile(r'(?<![\w)])(?:func_[0-9A-F]+|ps3_indirect_call|ps3_indirect_call_to|lv2_syscall|ps3_hle_call)'
                  r'\((?:0x[0-9A-F]+u?, )?ctx')
SO = r'\(\(ctx->xer >> 31\) & 1u\)'


class Refused(Exception):
    pass


def _h(s):
    return int(s.rstrip('u'), 16)


def _bits(mask):
    return [k for k in range(32) if mask >> (31 - k) & 1]


def _pack(mask):
    """the bits of a mask as one word"""
    return ' | '.join('((uint32_t)_cb%d << %d)' % (k, 31 - k) for k in _bits(mask)) or '0u'


def _unpack(mask, word):
    return ' '.join('_cb%d = (%s >> %d) & 1u;' % (k, word, 31 - k) for k in _bits(mask))


def rewrite(line):
    """-> (new line, bits read, bits written); the reads come before the writes"""
    if 'ctx->cr' not in line and 'ctx->xer' not in line:
        return line, 0, 0
    r = w = 0
    t = line

    def field(sh):
        nonlocal w
        w |= 0xF << sh
        return 28 - sh

    # integer compares: 98 % of all writes
    def icmp(m):
        k = field(int(m.group(1)))
        return '_cb%d = a < b; _cb%d = a > b; _cb%d = a == b; _cb%d = 0; }' % (k, k + 1, k + 2, k + 3)
    t = re.sub(r'uint32_t cr_val = \(\(a < b\) \? 8 : \(a > b\) \? 4 : 2\) \| ' + SO +
               r'; ctx->cr = \(ctx->cr & ~\(0xFu << (\d+)\)\) \| \(cr_val << \1\); \}', icmp, t)

    def fcmp(m):
        k = field(int(m.group(1)))
        return '_cb%d = a < b; _cb%d = a > b; _cb%d = a == b; _cb%d = a != a || b != b; }' % (k, k + 1, k + 2, k + 3)
    t = re.sub(r'uint32_t cr_val = \(a != a \|\| b != b\) \? 1 : \(a < b\) \? 8 : \(a > b\) \? 4 : 2; '
               r'ctx->cr = \(ctx->cr & ~\(0xFu << (\d+)\)\) \| \(cr_val << \1\); \}', fcmp, t)

    def record(m):
        field(28)
        return '_cb0 = _r < 0; _cb1 = _r > 0; _cb2 = _r == 0; _cb3 = 0; }'
    t = re.sub(r'uint32_t _c = \(_r < 0\) \? 8u : \(_r > 0\) \? 4u : 2u; _c \|= \(uint32_t\)' + SO +
               r'; ctx->cr = \(ctx->cr & 0x0FFFFFFFu\) \| \(_c << 28\); \}', record, t)

    def cond(m):
        field(28)
        return '_cb0 = 0; _cb1 = 0; _cb2 = _sc != 0; _cb3 = 0;'
    t = re.sub(r'ctx->cr = \(ctx->cr & ~\(0xFu << 28\)\) \| \(_sc \? \(2u << 28\) : 0u\) \| \(\(ctx->xer >> 31\) << 28\);', cond, t)

    def logic(m):
        nonlocal r, w
        a, b, d = int(m.group(1)), int(m.group(2)), int(m.group(3))
        r |= 1 << (31 - a) | 1 << (31 - b)
        w |= 1 << (31 - d)
        return '{ uint32_t a = _cb%d; uint32_t b = _cb%d; _cb%d = (%s) != 0; }' % (a, b, d, m.group(4))
    t = re.sub(r'\{ uint32_t a = \(ctx->cr >> \(31 - (\d+)\)\) & 1; uint32_t b = \(ctx->cr >> \(31 - (\d+)\)\) & 1; '
               r'ctx->cr = \(ctx->cr & ~\(1u << \(31 - (\d+)\)\)\) \| \(\((.*)\) << \(31 - \3\)\); \}', logic, t)

    def mcrf(m):
        nonlocal r
        s = 28 - int(m.group(1))
        r |= 0xF << int(m.group(1))
        d = field(int(m.group(2)))
        return ('{ ' + ' '.join('const bool _m%d = _cb%d;' % (i, s + i) for i in range(4)) + ' ' +
                ' '.join('_cb%d = _m%d;' % (d + i, i) for i in range(4)) + ' }')
    t = re.sub(r'\{ uint32_t field = \(ctx->cr >> (\d+)\) & 0xF; ctx->cr = \(ctx->cr & ~\(0xFu << (\d+)\)\) \| \(field << \2\); \}', mcrf, t)

    # a branch on one bit
    def bit(m):
        nonlocal r
        r |= 1 << int(m.group(1))
        return '_cb%d' % (31 - int(m.group(1)))
    t = re.sub(r'\(\(ctx->cr >> (\d+)\) & 1\)', bit, t)

    # mfcr, mfocrf
    def mf(m):
        nonlocal r
        mask = _h(m.group(1)) if m.group(1) else ALL
        r |= mask
        return '= ' + _pack(mask) + ';'
    t = re.sub(r'(?<=\] )= ctx->cr(?: & (0x[0-9A-F]+u))?;', mf, t)

    # whatever else replaces a part of the register: vector compares, mtcrf, fmadd.
    def part(m):
        nonlocal w
        mask = _h(m.group(1)) if m.group(1) else ~_h(m.group(2)) & ALL
        w |= mask
        return '{ const uint32_t _v = %s; %s }' % (m.group(3), _unpack(mask, '_v'))
    t = re.sub(r'ctx->cr = \(ctx->cr & (?:~(0x[0-9A-F]+u)|(0x[0-9A-F]+u))\) \| (\((?:[^;{}])*\));', part, t)

    def mtcr(m):
        nonlocal w
        w |= ALL
        return '{ const uint32_t _v = %s; %s }' % (m.group(1), _unpack(ALL, '_v'))
    t = re.sub(r'ctx->cr = (\(uint32_t\)ctx->gpr\[\d+\]);', mtcr, t)

    if 'ctx->xer' in t:
        def cread(m):
            nonlocal r
            r |= CA
            return '(_xer >> 29) & 1'
        t = re.sub(r'\(ctx->xer >> 29\) & 1', cread, t)

        def cwrite(m):
            nonlocal w
            w |= CA
            return '_xer = '
        t = re.sub(r'ctx->xer = \(ctx->xer & ~\(1u << 29\)\) \| ', cwrite, t)

        def sra(m):
            nonlocal w
            w |= CA
            return m.group(1) + '(&_xer,'
        t = re.sub(r'(ppc_sra[wd])\(&ctx->xer,', sra, t)
    if re.search(r'ctx->(cr|xer)\b', t):
        raise Refused('not known: ' + line.strip()[:200])
    return t, r, w


class Func:
    __slots__ = 'name file start end new R W succ pred call tramp entry after'.split()


def parse(path, lines):
    out = []
    cur = None
    for n, l in enumerate(lines):
        m = FN.match(l)
        if m:
            cur = Func()
            cur.name, cur.file, cur.start = m.group(1), path, n
        elif cur is not None and l.startswith('}'):
            cur.end = n
            out.append(cur)
            cur = None
    return out


def graph(fn, lines):
    body = lines[fn.start + 1:fn.end]
    n = len(body)
    label = {}
    for i, l in enumerate(body):
        m = re.match(r'(loc_[0-9A-F]+):', l)
        if m:
            label[m.group(1)] = i
    fn.new, fn.R, fn.W, fn.call, fn.tramp = [], [0] * n, [0] * n, [False] * n, []
    fn.succ, fn.pred = [None] * n, [[] for _ in range(n)]
    for i, l in enumerate(body):
        t, fn.R[i], fn.W[i] = rewrite(l)
        fn.new.append(t)
        st = l.strip()
        s = [label[g] for g in re.findall(r'goto (loc_[0-9A-F]+)', l)]
        fn.tramp += [(i, x) for x in TRAMP.findall(l)]
        fn.call[i] = CALL.search(l) is not None
        cond = st.startswith('if (') and not st.startswith('if (1)')
        ends = (st.startswith(('return', 'goto', '{ g_trampoline_fn', 'switch (', 'if (1) goto')) or
                (not cond and re.search(r'return;(\s*/\*.*\*/)?$', st)))
        if not ends and i + 1 < n:
            s.append(i + 1)
        fn.succ[i] = s
        for x in s:
            fn.pred[x].append(i)
    fn.entry = 0
    fn.after = []


def live(fn, entry):
    """backwards over the function; entry: name -> entry set of the pieces it jumps to"""
    n = len(fn.R)
    if not n:
        return
    out = [0] * n
    for i, x in fn.tramp:
        out[i] |= entry.get(x, 0)
    lv = [0] * n
    after = [0] * n
    work, queued = list(range(n)), [True] * n
    while work:
        i = work.pop()
        queued[i] = False
        o = out[i]
        for s in fn.succ[i]:
            o |= lv[s]
        if fn.call[i]:
            after[i] = o & VOLATILE
            o &= ~VOLATILE
        v = (o & ~fn.W[i]) | fn.R[i]
        if v != lv[i]:
            lv[i] = v
            for p in fn.pred[i]:
                if not queued[p]:
                    queued[p] = True
                    work.append(p)
    fn.entry = lv[0]
    fn.after = [(i, m) for i, m in enumerate(after) if m]


def run(files):
    """files: {path: [lines]} -> ({path: [lines]}, functions)"""
    funcs = []
    for path, lines in files.items():
        fs = parse(path, lines)
        for fn in fs:
            graph(fn, lines)
        funcs += fs
    # A piece may stand in several files; whoever jumps to the name gets one of them, so all of them count.
    entry = collections.defaultdict(int)
    users = collections.defaultdict(list)
    for fn in funcs:
        for x in {x for _, x in fn.tramp}:
            users[x].append(fn)
    todo = funcs
    while todo:
        again = {}
        for fn in todo:
            live(fn, entry)
            if fn.entry & ~entry[fn.name]:
                entry[fn.name] |= fn.entry
                for u in users[fn.name]:
                    again[id(u)] = u
        todo = list(again.values())
    for fn in funcs:
        if entry[fn.name] & CA or any(m & CA for _, m in fn.after):
            raise Refused('the carry crosses a boundary of func_' + fn.name)
    out = {}
    by = collections.defaultdict(list)
    for fn in funcs:
        by[fn.file].append(fn)
    for path, lines in files.items():
        new = []
        at = 0
        for fn in by[path]:
            new += lines[at:fn.start + 1]
            body = fn.new
            for i, x in fn.tramp:
                m = entry[x] & ALL
                if m:
                    body[i] = TRAMP.sub(lambda g: 'ctx->cr = (ctx->cr & 0x%08Xu) | %s; %s' % (~m & ALL, _pack(m), g.group(0))
                                        if entry[g.group(1)] & ALL == m else g.group(0), body[i])
            used = 0
            for i in range(len(body)):
                used |= fn.R[i] | fn.W[i]
            for i, x in fn.tramp:
                used |= entry[x]
            decl = []
            if used & ALL:
                e = fn.entry & ALL
                decl.append('    bool ' + ', '.join(
                    '_cb%d = %s' % (k, '(ctx->cr >> %d) & 1u' % (31 - k) if e >> (31 - k) & 1 else '0') for k in _bits(used & ALL)) + ';\n')
            if used & CA:
                decl.append('    uint32_t _xer = 0;\n')
            head = 1 if body and body[0].strip() == 'PPU_MM_SNAP' else 0
            new += body[:head] + decl + body[head:]
            at = fn.end
        new += lines[at:]
        out[path] = new
    return out, funcs


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('dir')
    ap.add_argument('--out', help='write there instead of in place')
    ap.add_argument('--report', action='store_true')
    a = ap.parse_args()
    paths = sorted(glob.glob(os.path.join(a.dir, 'ppu_recomp*.cpp')))
    files = {}
    for p in paths:
        with open(p, encoding='utf-8') as f:
            files[p] = f.readlines()
    done = sum(1 for ls in files.values() for l in ls if re.match(r'    bool _cb\d+ = ', l) or l == '    uint32_t _xer = 0;\n')
    if done:
        print('[ppu_flags] already done (%d functions)' % done)
        return 0
    try:
        out, funcs = run(files)
    except Refused as e:
        print('[ppu_flags] left as it is: %s' % e, file=sys.stderr)
        return 1
    for p, lines in out.items():
        q = os.path.join(a.out, os.path.basename(p)) if a.out else p
        with open(q + '.tmp', 'w', encoding='utf-8') as f:
            f.writelines(lines)
        os.replace(q + '.tmp', q)
    ent = [f for f in funcs if f.entry]
    aft = [f for f in funcs if f.after]
    print('[ppu_flags] %d functions; %d take flags at entry, %d read a volatile one after a call' % (len(funcs), len(ent), len(aft)))
    if a.report:
        jumped = {x for f in funcs for _, x in f.tramp}
        for f in ent:
            print('entry  func_%s %08X%s' % (f.name, f.entry & ALL, '' if f.name in jumped else '  (nobody jumps to it)'))
        for f in aft:
            for i, m in f.after:
                print('after  func_%s:%d %08X' % (f.name, f.start + 2 + i, m & ALL))
    return 0


if __name__ == '__main__':
    sys.exit(main())
