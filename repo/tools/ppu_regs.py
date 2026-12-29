#!/usr/bin/env python3
"""ppu_regs.py -- keep the volatile registers of lifted PPU code in locals, and store only those somebody reads.

A lifted function works on ctx->gpr, ctx->fpr and ctx->vr. The host compiler can keep them in host registers in
between, but at every call and every return it must write back each one that changed: it cannot know that a caller
never looks at r5 or f9 again. Most registers a function changes are such temporaries.

This pass reads the whole output of the lifter and works out, for every function, which volatile registers
(r0 r3-r12, f0-f13, v0-v19) are read before they are written (its entry set, callees included) and which its callers
read after it returns (its exit set). Then each function gets one local per volatile register it names, loaded from
ctx at the start, and

  * before a direct call, stores those in the entry set of the callee; before any other call, every register the ABI
    can pass an argument in, and the other integer ones;
  * after a call, loads those it uses later;
  * before a return, stores its exit set; before a jump to another piece, the entry set of the piece.

Of all these only the registers the function may have written since ctx last had them are stored (see plan()).
Everything not volatile stays in ctx as it was.

  python3 repo/tools/ppu_regs.py recompiled [--out DIR] [--report]

Run it after ppu_flags.py. Running it over its own output changes nothing. Test: repo/tools/test_ppu_passes.py
"""
import argparse
import collections
import glob
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ppu_flags as pf  # noqa: E402

KIND = {'gpr': (0, 'g'), 'fpr': (32, 'f'), 'vr': (64, 'v')}


def bits(base, regs):
    m = 0
    for r in regs:
        m |= 1 << (base + r)
    return m


V = bits(0, [0] + list(range(3, 13))) | bits(32, range(14)) | bits(64, range(20))
ARGS = bits(0, range(3, 11)) | bits(32, range(1, 14)) | bits(64, range(2, 14))
# What a caller nobody can see (the runtime, a virtual call) may read after a return: all volatile integer registers
# -- code of this title does take structures in r3-r10 -- and the first results of the other two files. The solver
# adds to it whatever some function reads after an indirect call.
RESULT = bits(0, [0] + list(range(3, 13))) | bits(32, [1, 2]) | bits(64, [2])
# A register "needed" by an indirect call only because an argument could be in it. That need goes up to the callers,
# but not past an earlier call: nobody counts on a callee to leave an argument for the next one in place.
SOFT = 96
TOKEN = re.compile(r'ctx->(gpr|fpr|vr)\[(\d+)\]( = |\s*[-+]= )?')
DEST = [re.compile(p) for p in (
    r'vmx_v?\w+\((?=&ctx->vr\[)', r'vm_raw_ld16\((?=&ctx->vr\[)', r'ppu_vstu4\((?=&ctx->vr\[)',
    r'\bd ?= ?\(uint(?:8|16|32|64)_t\*\)(?=&ctx->vr\[)', r'memcpy\((?=&ctx->(?:vr|fpr)\[)',
    r'\(\(uint8_t\*\)(?=&ctx->vr\[\d+\]\)\[i\] = )')]
DIRECT = re.compile(r'(?<![\w)])func_([0-9A-F]+)\(ctx\)')
OTHER = re.compile(r'(?<![\w)])(?:ps3_indirect_call|ps3_indirect_call_to|ps3_hle_call|lv2_syscall|port_\w+|ppu_\w+)\((?:[^()]*, )?ctx(?=[,)])')
HARMLESS = ('ppu_mtfsb(', 'ppu_mtfsf(', 'ppu_mcrfs(')


def uses(line):
    """-> (read, written) of the volatile registers; a register both read and written counts as read first"""
    if 'ctx->gpr[' not in line and 'pr[' not in line and 'ctx->vr[' not in line:
        return 0, 0
    dest = set()
    if '&ctx->' in line:
        for p in DEST:
            for m in p.finditer(line):
                dest.add(m.end() + 1)
    r = w = 0
    for m in TOKEN.finditer(line):
        b = 1 << (KIND[m.group(1)][0] + int(m.group(2)))
        op = m.group(3)
        if op == ' = ' or m.start() in dest:
            w |= b
        elif op:
            r |= b
            w |= b
        else:
            r |= b
    return r & V, w & V


class Fn:
    __slots__ = 'name file start end nodes succ pred E X used full'.split()


def build(name, path, start, lines, end):
    """nodes: [first line, last line, kind, target, gen, kill]; kind: '' block, 'd' direct call, 'i' other call, 'r' return"""
    fn = Fn()
    fn.name, fn.file, fn.start, fn.end = name, path, start, end
    body = lines[start + 1:end]
    n = len(body)
    label = {}
    leaders = {0}
    info = []
    fn.used = 0
    for i, l in enumerate(body):
        st = l.strip()
        m = re.match(r'(loc_[0-9A-F]+):', l)
        if m:
            label[m.group(1)] = i
            leaders.add(i)
        jumps = re.findall(r'goto (loc_[0-9A-F]+)', l)
        tramp = pf.TRAMP.findall(l)
        d = DIRECT.search(l)
        o = OTHER.search(l) if not d else None
        if o and l[o.start():].startswith(HARMLESS):
            o = None
        cond = st.startswith('if (') and not st.startswith('if (1)')
        ret = re.search(r'\breturn;', l) is not None
        ends = (st.startswith(('return', 'goto', '{ ctx->cr = ', '{ g_trampoline_fn', 'switch (', 'if (1) goto')) or
                (not cond and re.search(r'return;(\s*/\*.*\*/)?$', st) is not None))
        r, w = uses(l)
        fn.used |= r | w
        if (jumps or tramp or d or o or ret):
            if (r | w) and not st.startswith(('if (', 'ctx->lr')) and not (o and not ret and not jumps):
                raise pf.Refused('registers on a line that leaves the code: ' + st[:160])
            leaders.add(i)
            leaders.add(i + 1)
        info.append((r, w, jumps, tramp, d.group(1) if d else None, o is not None, ret, ends))
    order = sorted(x for x in leaders if x < n)
    index = {x: k for k, x in enumerate(order)}
    fn.nodes, fn.succ = [], []
    for k, a in enumerate(order):
        b = order[k + 1] if k + 1 < len(order) else n
        r, w, jumps, tramp, d, o, ret, ends = info[b - 1]
        gen = kill = 0
        for i in range(a, b):
            gen |= info[i][0] & ~kill
            kill |= info[i][1]
        kind = 'd' if d else 'i' if o else ''
        fn.nodes.append([a, b, kind, d, gen, kill, tramp, ret])
        s = [index[label[j]] for j in jumps]
        if not ends and b < n:
            s.append(index[b])
        fn.succ.append(s)
        if not ends and b >= n:
            fn.nodes[-1][7] = True          # runs off the end: a return
    fn.pred = [[] for _ in order]
    for k, s in enumerate(fn.succ):
        for x in s:
            fn.pred[x].append(k)
    fn.E = fn.X = 0
    fn.full = None
    return fn


class Program:
    def __init__(self, files):
        self.files = files
        self.fns = []
        for path, lines in files.items():
            for f in pf.parse(path, lines):
                self.fns.append(build(f.name, path, f.start, lines, f.end))
        self.by = collections.defaultdict(list)
        self.users = collections.defaultdict(set)
        for i, f in enumerate(self.fns):
            self.by[f.name].append(i)
            for nd in f.nodes:
                if nd[3]:
                    self.users[nd[3]].add(i)
                for t in nd[6]:
                    self.users[t].add(i)
        self.E = collections.defaultdict(int)
        self.X = collections.defaultdict(int)
        self.after_other = 0
        self.why = collections.defaultdict(list)

    def pass_one(self, i, note=False):
        """liveness of one function -> [(callee, live after it)]"""
        f = self.fns[i]
        n = len(f.nodes)
        if not n:
            return []
        x = self.X[f.name] | self.after_other | RESULT
        live = [0] * n
        out = [0] * n
        full = [0] * n
        work, queued = list(range(n)), [True] * n
        while work:
            k = work.pop()
            queued[k] = False
            nd = f.nodes[k]
            o = 0
            for s in f.succ[k]:
                o |= live[s]
            for t in nd[6]:
                o |= self.E[t]
            if nd[7] and not nd[6]:
                o |= x
            out[k] = o & V
            full[k] = o
            if nd[2] == 'd':
                v = self.E[nd[3]]
            elif nd[2] == 'i':
                v = ARGS << SOFT | nd[4]
            else:
                v = nd[4] | (o & ~(nd[5] | nd[5] << SOFT))
            if v != live[k]:
                live[k] = v
                for p in f.pred[k]:
                    if not queued[p]:
                        queued[p] = True
                        work.append(p)
        f.E = live[0]
        f.full = full
        return [(nd[2], nd[3], out[k], k) for k, nd in enumerate(f.nodes) if nd[2]]

    def solve(self):
        todo = list(range(len(self.fns)))
        inq = [True] * len(self.fns)
        rounds = 0
        while todo:
            i = todo.pop()
            inq[i] = False
            rounds += 1
            f = self.fns[i]
            for kind, t, a, k in self.pass_one(i):
                if kind == 'd':
                    if a & ~self.X[t]:
                        self.X[t] |= a
                        for j in self.by[t]:
                            if not inq[j]:
                                inq[j] = True
                                todo.append(j)
                elif a & ~self.after_other:
                    new = a & ~(self.after_other | RESULT)
                    if new:
                        self.why[new].append((f.name, f.start + 2 + f.nodes[k][0]))
                    self.after_other |= a
                    if new:
                        for j in range(len(self.fns)):
                            if not inq[j]:
                                inq[j] = True
                                todo.append(j)
            # a piece returns to the callers of whoever jumped to it
            x = self.X[f.name]
            for nd in f.nodes:
                for t in nd[6]:
                    if x & ~self.X[t]:
                        self.X[t] |= x
                        for j in self.by[t]:
                            if not inq[j]:
                                inq[j] = True
                                todo.append(j)
            if f.E & ~self.E[f.name]:
                self.E[f.name] |= f.E
                for j in self.users[f.name]:
                    if not inq[j]:
                        inq[j] = True
                        todo.append(j)
        return rounds


def names(m):
    return ' '.join('%s%d' % (c, r) for base, c in ((0, 'r'), (32, 'f'), (64, 'v')) for r in range(32) if m >> (base + r) & 1)


INDIRECT = bits(0, [0] + list(range(3, 13))) | ARGS
LOCAL = {'gpr': 'gv', 'fpr': 'fv', 'vr': 'vv'}
FILES = ((0, 'gpr', 'uint64_t'), (32, 'fpr', 'double'), (64, 'vr', 'alignas(16) ppu_vr'))


def moves(m, store):
    """ctx->gpr[3] = gv3; ... for the registers of a mask, or the other way round"""
    out = []
    for base, name, _ in FILES:
        for r in range(32):
            if m >> (base + r) & 1:
                a, b = 'ctx->%s[%d]' % (name, r), '%s%d' % (LOCAL[name], r)
                out.append('%s = %s;' % ((a, b) if store else (b, a)))
    return ' '.join(out)


def plan(P, f):
    """-> per node: registers to store before it leaves the function, registers to load after it comes back

    ctx holds the value of a register again after every call, so only one the function has written since then has
    to be stored; and a load is for a register whose local is used later, a store on some other path included."""
    n = len(f.nodes)
    T = f.used
    planes = lambda m: (m | m >> SOFT) & T
    x = (P.X[f.name] | P.after_other | RESULT) & T
    dirty = [0] * n                 # at the start of a node: may have been written since ctx had it
    work, queued = list(range(n - 1, -1, -1)), [True] * n
    while work:
        k = work.pop()
        queued[k] = False
        nd = f.nodes[k]
        o = 0 if nd[2] else dirty[k] | nd[5]
        for s in f.succ[k]:
            if o & ~dirty[s]:
                dirty[s] |= o
                if not queued[s]:
                    queued[s] = True
                    work.append(s)
    store = [{} for _ in range(n)]
    uses = [0] * n
    for k, (a, b, kind, d, gen, kill, tramp, ret) in enumerate(f.nodes):
        st = store[k]
        if kind:
            st['call'] = (planes(P.E[d]) if kind == 'd' else INDIRECT & T) & dirty[k]
        for t in tramp:
            st[t] = planes(P.E[t]) & dirty[k]
        if ret and not kind and not tramp:
            st['ret'] = x & (dirty[k] | kill)
        for m in st.values():
            uses[k] |= m
    live = [0] * n
    after = [0] * n
    work, queued = list(range(n)), [True] * n
    while work:
        k = work.pop()
        queued[k] = False
        nd = f.nodes[k]
        o = 0
        for s in f.succ[k]:
            o |= live[s]
        after[k] = o
        # a block that runs off the end of the function stores after its last line
        v = uses[k] if nd[2] else nd[4] | ((o | uses[k]) & ~nd[5])
        if v != live[k]:
            live[k] = v
            for q in f.pred[k]:
                if not queued[q]:
                    queued[q] = True
                    work.append(q)
    return store, after, live[0] if n else 0


def emit(P, i):
    """the new body of one function"""
    f = P.fns[i]
    body = P.files[f.file][f.start + 1:f.end]
    T = f.used
    if not T:
        return body

    def local(m):
        k, r = m.group(1), int(m.group(2))
        return '%s%d' % (LOCAL[k], r) if V >> (KIND[k][0] + r) & 1 else m.group(0)
    new = [re.sub(r'ctx->(gpr|fpr|vr)\[(\d+)\]', local, l) for l in body]
    store, after, first = plan(P, f)
    for k, (a, b, kind, d, _, _, tramp, ret) in enumerate(f.nodes):
        l = new[b - 1]
        st = store[k]
        if tramp:
            l = re.sub(r'(?:ctx->cr = [^;]*; )?' + pf.TRAMP.pattern, lambda m: moves(st[m.group(1)], True) + ' ' + m.group(0), l)
        if kind:
            m = (DIRECT if kind == 'd' else OTHER).search(l)
            back = '' if ret else moves(after[k], False)
            l = l[:m.start()] + (moves(st['call'], True) + ' ').lstrip() + l[m.start():].rstrip('\n') + (' ' + back).rstrip() + '\n'
        elif st.get('ret'):
            x = moves(st['ret'], True)
            if re.search(r'\breturn;', l):
                l = re.sub(r'\breturn;', lambda m: '{ ' + x + ' return; }', l, count=1)
            else:
                l = l.rstrip('\n') + ' ' + x + '\n'
        new[b - 1] = l
    decl = ''
    for base, name, typ in FILES:
        rs = [r for r in range(32) if T >> (base + r) & 1]
        if rs:
            decl += '    %s ' % typ + ', '.join(
                '%s%d' % (LOCAL[name], r) + (' = ctx->%s[%d]' % (name, r) if first >> (base + r) & 1 else ' = {}') for r in rs) + ';\n'
    head = 1 if new and new[0].strip() == 'PPU_MM_SNAP' else 0
    return new[:head] + [decl] + new[head:]


def load(d):
    files = {}
    for p in sorted(glob.glob(os.path.join(d, 'ppu_recomp*.cpp'))):
        with open(p, encoding='utf-8') as f:
            files[p] = f.readlines()
    return files


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('dir')
    ap.add_argument('--out', help='write there instead of in place')
    ap.add_argument('--report', action='store_true')
    a = ap.parse_args()
    files = load(a.dir)
    if any(re.match(r'    (uint64_t gv|double fv|alignas\(16\) ppu_vr vv)\d+ = (ctx->|\{\})', l) for ls in files.values() for l in ls):
        print('[ppu_regs] already done')
        return 0
    try:
        P = Program(files)
    except pf.Refused as e:
        print('[ppu_regs] left as it is: %s' % e, file=sys.stderr)
        return 1
    P.solve()
    for i in range(len(P.fns)):
        P.pass_one(i)
    print('[ppu_regs] %d functions; read after a call nobody can see: %s' % (len(P.fns), names(P.after_other | RESULT)))
    if a.report:
        for m, w in P.why.items():
            print('  ', names(m), w[:3])
    at = collections.defaultdict(list)
    for i, f in enumerate(P.fns):
        at[f.file].append(i)
    for p, lines in files.items():
        out, pos = [], 0
        for i in at[p]:
            f = P.fns[i]
            out += lines[pos:f.start + 1] + emit(P, i)
            pos = f.end
        out += lines[pos:]
        q = os.path.join(a.out, os.path.basename(p)) if a.out else p
        with open(q + '.tmp', 'w', encoding='utf-8') as fh:
            fh.writelines(out)
        os.replace(q + '.tmp', q)
    return 0


if __name__ == '__main__':
    sys.exit(main())
