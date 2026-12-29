"""What of every register somebody still reads: nothing, its first word, or all of it. For spu_regcache.py.

An SPU has one kind of register, 128 bits wide, and a compiler keeps its integers, pointers and flags in the first
word of one, with whatever in the other three. The lift computes all four, with vector instructions, and a load of
one word is a load of sixteen bytes, a swap of their order and a rotation. This finds the values of which no more
than the first word is ever read, for spu_regcache.py to compute them as plain 32-bit numbers.

It is a backward pass over the whole module. For every point of the code, five sets of registers:
    word   somebody reads (at least) the first word
    whole  somebody reads more than that
    pass_  comes through to the return as it is: read if the caller reads it
    aword, awhole   the same as word and whole, by a call through a pointer: the arguments. Such a wish ends at the call
           before (but for $3): what a function leaves in its scratch registers is no argument of the next. A jump
           through a pointer is no such thing: it may be a switch that nobody recognised, whose cases read what this
           function has made, and that reaches back across calls (Havok: its loop kept the count in $84).
A call is seen from its own place: what passes through the called function is asked of this caller alone. So a
flag kept in $80 is not a vector because another caller of the same function has one there.

What is not known counts as reading everything. A job's module (`closed`) is entered at its start by the job manager,
and nobody else has the address of any of its functions; those of others can be called from outside, and hand back
what the ABI says. Code of a module that the lift left out, and the interpreter runs, is looked through for the
functions it calls (left_out).

To check: SPU_RC_CHECK=1 (spu_regcache.py) with -DSPU_RC_CHECKED, first on recorded jobs (PS3_JOBREPLAY), then in a race:
Havok's modules are tasks, not jobs, and are in no recording.
"""
import collections
import os
import re

ALL = (1 << 128) - 1


def bits(regs):
    return sum(1 << n for n in set(regs))


KEPT = bits(range(80, 128))
ABI = KEPT | bits(range(12))         # a return hands back or keeps these
HANDED = bits(range(3, 13))
ARGS = bits(range(3, 35))
FIRST = 7                            # link, stack pointer, environment
NOTHING = (0, 0, 0, 0, 0)

GPR = re.compile(r"ctx->gpr\[(\d+)\]")
WORD0 = re.compile(r"ctx->gpr\[(\d+)\]\._u(?:32|16)\[0\]")
MORE = re.compile(r"ctx->gpr\[(\d+)\](?!\._u(?:32|16)\[0\])")
SET = re.compile(r"ctx->gpr\[(\d+)\] = (.*)$", re.S)
OP = re.compile(r"spu_(\w+)\((.*)\)$", re.S)
STORE = re.compile(r"spu_ls_write128\(ctx, (.*), ctx->gpr\[(\d+)\]\)$")
LOAD = re.compile(r"spu_ls_read128\(ctx, (.*)\)$")
SAVE = re.compile(r"spu_ls_write128\(ctx, ctx->gpr\[1\]\._u32\[0\] \+ [^,]*, ctx->gpr\[(\d+)\]\)$")
ADDRESS = re.compile(r"\bspu_ila\((0x[0-9A-Fa-f]+|\d+)\)")
AFTER = re.compile(r"\bspu_drain_call\(ctx, (0x[0-9A-Fa-f]+|\d+)|\bspu_link\((0x[0-9A-Fa-f]+|\d+)\)")

# Every word of the result comes from the same word of the operands.
WISE = set("""a ai sf sfi ah ahi sfh sfhi and andi andbi andhi andc or ori orbi orhi orc xor xori xorbi xorhi nor nand eqv
ceq ceqi ceqh ceqhi ceqb ceqbi cgt cgti cgth cgthi cgtb cgtbi clgt clgti clgth clgthi clgtb clgtbi shl shli shlh shlhi
rot roti roth rothi rotm rotmi rothm rothmi rotma rotmai rotmah rotmahi mpy mpyi mpyu mpyui mpyh mpyhh mpyhhu mpya mpys
selb clz cntb xsbh xshw iohl addx sfx cg bg cgx bgx fa fs fm fma fms fnms fi frest frsqest fcgt fceq fcmgt fcmeq
csflt cflts cuflt cfltu absdb avgb sumb""".split())
# A quadword shifted by a count in the other's first word; to the right, the first word stays with itself.
LEFT = {"rotqby", "rotqbybi", "rotqbi", "shlqby", "shlqbybi", "shlqbi"}
RIGHT = {"rotqmby", "rotqmbybi", "rotqmbi"}
RIGHT_BY = {"rotqmbyi", "rotqmbii"}
# Made from the first word alone.
FROM_WORD = {"fsm", "fsmh", "fsmb", "cbd", "chd", "cwd", "cdd", "cbx", "chx", "cwx", "cdx"}

INT = r"(?:-?0x[0-9A-Fa-f]+|-?\d+)"
W, M32 = "({})", 0xFFFFFFFF


def u(n):
    return f"0x{n & M32:X}u"


def _shift(kind, n):
    """An immediate shift of a word, as the instruction masks its count."""
    n = int(n, 0)
    if kind == "shli":
        n &= 63
        return lambda a: f"{a} << {n}" if 0 < n < 32 else a if not n else "0u"
    if kind == "roti":
        n &= 31
        return lambda a: f"({a} << {n}) | ({a} >> {32 - n})" if n else a
    n = -n & 63
    if kind == "rotmi":
        return lambda a: f"{a} >> {n}" if 0 < n < 32 else a if not n else "0u"
    return lambda a: f"(uint32_t)((int32_t){a} >> {min(n, 31)})"


def _half(n):
    n = int(n, 0) & 0xFFFF
    return n << 16 | n


def _byte(n):
    return (int(n, 0) & 0xFF) * 0x01010101


# The same operation on the first word alone. a, b, c: its operands as uint32_t; n: an immediate.
PLAIN = {
    "a": lambda a, b: f"{a} + {b}", "ai": lambda a, n: f"{a} + {u(int(n, 0))}" if int(n, 0) else a,
    "sf": lambda a, b: f"{b} - {a}", "sfi": lambda a, n: f"{u(int(n, 0))} - {a}",
    "addx": lambda a, b, c: f"{a} + {b} + ({c} & 1u)", "sfx": lambda a, b, c: f"{b} + ~{a} + ({c} & 1u)",
    "cg": lambda a, b: f"(uint32_t)(((uint64_t){a} + {b}) >> 32)", "bg": lambda a, b: f"(uint32_t)({b} >= {a})",
    "and": lambda a, b: f"{a} & {b}", "andc": lambda a, b: f"{a} & ~{b}", "or": lambda a, b: f"{a} | {b}",
    "orc": lambda a, b: f"{a} | ~{b}", "xor": lambda a, b: f"{a} ^ {b}", "nor": lambda a, b: f"~({a} | {b})",
    "nand": lambda a, b: f"~({a} & {b})", "eqv": lambda a, b: f"~({a} ^ {b})",
    "andi": lambda a, n: f"{a} & {u(int(n, 0))}", "ori": lambda a, n: f"{a} | {u(int(n, 0))}" if int(n, 0) else a,
    "xori": lambda a, n: f"{a} ^ {u(int(n, 0))}",
    "andhi": lambda a, n: f"{a} & {u(_half(n))}", "orhi": lambda a, n: f"{a} | {u(_half(n))}",
    "xorhi": lambda a, n: f"{a} ^ {u(_half(n))}", "andbi": lambda a, n: f"{a} & {u(_byte(n))}",
    "orbi": lambda a, n: f"{a} | {u(_byte(n))}", "xorbi": lambda a, n: f"{a} ^ {u(_byte(n))}",
    "iohl": lambda a, n: f"{a} | {u(int(n, 0) & 0xFFFF)}",
    "ceq": lambda a, b: f"-(uint32_t)({a} == {b})", "ceqi": lambda a, n: f"-(uint32_t)({a} == {u(int(n, 0))})",
    "cgt": lambda a, b: f"-(uint32_t)((int32_t){a} > (int32_t){b})", "cgti": lambda a, n: f"-(uint32_t)((int32_t){a} > {int(n, 0)})",
    "clgt": lambda a, b: f"-(uint32_t)({a} > {b})", "clgti": lambda a, n: f"-(uint32_t)({a} > {u(int(n, 0))})",
    "shl": lambda a, b: f"spu_rc_shl({a}, {b})", "rotm": lambda a, b: f"spu_rc_rotm({a}, {b})",
    "rotma": lambda a, b: f"spu_rc_rotma({a}, {b})", "rot": lambda a, b: f"spu_rc_rot({a}, {b})",
    "shli": lambda a, n: _shift("shli", n)(a), "roti": lambda a, n: _shift("roti", n)(a),
    "rotmi": lambda a, n: _shift("rotmi", n)(a), "rotmai": lambda a, n: _shift("rotmai", n)(a),
    "selb": lambda a, b, c: f"({a} & ~{c}) | ({b} & {c})",
    "xshw": lambda a: f"(uint32_t)(int32_t)(int16_t){a}",
    "xsbh": lambda a: f"((uint32_t)(int32_t)(int8_t)({a} >> 16) << 16) | (uint16_t)(int8_t){a}",
    "clz": lambda a: f"(uint32_t)spu_clz32({a})",
    "mpy": lambda a, b: f"(uint32_t)((int32_t)(int16_t){a} * (int16_t){b})",
    "mpyi": lambda a, n: f"(uint32_t)((int32_t)(int16_t){a} * {int(n, 0)})",
    "mpyu": lambda a, b: f"(uint32_t)(uint16_t){a} * (uint16_t){b}",
    "mpyui": lambda a, n: f"(uint32_t)(uint16_t){a} * {u(int(n, 0) & 0xFFFF)}",
    "mpyh": lambda a, b: f"(({a} >> 16) * (uint32_t)(uint16_t){b}) << 16",
    "mpya": lambda a, b, c: f"(uint32_t)((int32_t)(int16_t){a} * (int16_t){b}) + {c}",
    "fsm": lambda a: f"-(({a} >> 3) & 1u)",
    "rotqmbyi": lambda a, n: (lambda s: "0u" if s > 3 else f"{a} >> {8 * s}" if s else a)(-int(n, 0) & 31),
    "rotqmbii": lambda a, n: (lambda s: f"{a} >> {s}" if s else a)(-int(n, 0) & 7),
    "il": lambda n: u(int(n, 0)), "ila": lambda n: u(int(n, 0) & 0x3FFFF), "ilh": lambda n: u(_half(n)),
    "ilhu": lambda n: u((int(n, 0) & 0xFFFF) << 16), "link": lambda n: u(int(n, 0)),
    "fsmbi": lambda n: u(sum(0xFF << 24 - 8 * i for i in range(4) if int(n, 0) >> 15 - i & 1)),
}
BITWISE = {"and", "andc", "or", "orc", "xor", "nor", "nand", "eqv", "selb"}
CONSTANT = {"il", "ila", "ilh", "ilhu", "link", "fsmbi"}


def low(s):
    return bits(int(x) for x in WORD0.findall(s))


def more(s):
    return bits(int(x) for x in MORE.findall(s))


MAKES = re.compile(r"spu_(?:(c[bhw][dx])|(cd[dx]))\(")
DUP = re.compile(r"spu_ila\((?:0x10203|66051)\)$")
COPY = re.compile(r"spu_(?:ori|shlqbyi|ai)\(ctx->gpr\[(\d+)\], 0\)$")
SHUFB = re.compile(r"\bspu_shufb\((ctx->gpr\[\d+\]), (ctx->gpr\[\d+\]), ctx->gpr\[(\d+)\]\)")
SHUFFLES = {"i": "spu_shufb_ins({0}, {1}, ctx->gpr[{2}])", "d": "spu_shufb_insd({0}, {1}, ctx->gpr[{2}])", "w": "spu_shufb_dup({0})"}


def constant(e, known, pool):
    """The four words that this expression makes, if they can be known. pool: address -> the quadword of the image there."""
    m = LOAD.match(e)
    if m:
        return pool(int(m[1], 0) & 0x3FFF0) if re.match(r"0x[0-9A-Fa-f]+$", m[1]) else None
    m = re.match(rf"spu_(il|ila|ilh|ilhu|fsmbi)\(({INT})\)$", e)
    if m and m[1] == "fsmbi":
        n = int(m[2], 0)
        return tuple(sum(0xFF << 24 - 8 * i for i in range(4) if n >> 15 - 4 * j - i & 1) for j in range(4))
    if m:
        n = int(m[2], 0)
        return (n & M32 if m[1] == "il" else n & 0x3FFFF if m[1] == "ila" else _half(m[2]) if m[1] == "ilh" else (n & 0xFFFF) << 16,) * 4
    m = re.match(rf"spu_iohl\(ctx->gpr\[(\d+)\], ({INT})\)$", e)
    x = known.get(int(m[1])) if m else None
    return tuple(w | int(m[2], 0) & 0xFFFF for w in x) if isinstance(x, tuple) else None


def steady(functions, words):
    """constant()'s pool: the quadwords of the module's image that can be controls of a shuffle and that none of its code
    stores to by name. All zeros is a variable's place."""
    stored = {int(x, 0) & 0x3FFF0 for b in functions.values() for l in b for x in re.findall(r"spu_ls_write128\(ctx, (0x[0-9A-Fa-f]+),", l)}

    def pool(at):
        x = tuple((words or {}).get(at + 4 * i) for i in range(4))
        if at in stored or None in x or not any(x) or any(0x20 <= w >> s & 0xFF < 0x80 for w in x for s in (0, 8, 16, 24)):
            return None
        return x
    return pool


def shuffled(a, b, c, x):
    """spu_shufb by a control that is known: spu_perm_c if the bytes are all of one operand. The numbers at the end are for
    spu_regcache.shape(), which fingerprints the code as it was."""
    if os.environ.get("SPU_RC_CHECK"):       # is it so?
        return f"spu_shufb_same({a}, {b}, ctx->gpr[{c}], {', '.join(u(w) for w in x)})"
    b8 = [w >> s & 0xFF for w in x for s in (24, 16, 8, 0)]
    of = {n >> 4 & 1 for n in b8 if n < 0x80}
    if len(of) == 2 and a != b:
        return f"spu_shufb_c({a}, {b}, {', '.join(u(w) for w in x)}, {c})"
    one = 1 if of == {1} else 0
    y = [sum((n & 0xEF if n < 0x80 else n) << 24 - 8 * i for i, n in enumerate(b8[4 * j:4 * j + 4])) for j in range(4)]
    return f"spu_perm_c({(a, b)[one]}, {', '.join(u(w) for w in y)}, {c}, {GPR.match((b, a)[one])[1]}, {one})"


BY_CONSTANT = {"shufb_c", "perm_c"}


def sources(args, i):
    """The words that word i of such a shuffle comes from: {(operand, which of its words)}."""
    k = 2 if args[1].startswith("ctx") else 1
    w = int(args[k + i].rstrip("u"), 0)
    return {(args[n >> 4 & 1 if k == 2 else 0], (n & 15) >> 2) for n in (w >> s & 0xFF for s in (0, 8, 16, 24)) if n < 0x80}


def one_word(args, i):
    """(operand, word) if word i of such a shuffle is just that one, None if there is more to it."""
    k = 2 if args[1].startswith("ctx") else 1
    w = int(args[k + i].rstrip("u"), 0)
    n = w >> 24
    return (args[n >> 4 & 1 if k == 2 else 0], (n & 15) >> 2) if n < 0x80 and not n & 3 and w == n * 0x01010101 + 0x00010203 else None


def controls(functions, itemize, entered, passes, words=None, keep=lambda body: False):
    """The shuffles whose control is known, on every way there and through every function on that way: one made by
    cbd/chd/cwd (they become spu_shufb_ins), by cdd (spu_shufb_insd), the constant that copies the first word to all four
    (spu_shufb_dup), or any other constant (shuffled()). entered: functions somebody can come to with anything in the registers.
    keep(body): the control's register is wanted in this one all the same, so not shuffled()."""
    pool = steady(functions, words)
    parsed = {f: itemize(b) for f, b in functions.items()}
    if not any(SHUFB.search(l) for b in functions.values() for l in b):
        return functions
    at = {f: {} for f in entered}            # function or label of one -> register: kind, on every way seen there
    todo = set(functions)

    def meet(place, known):
        old = at.get(place)
        new = dict(known) if old is None else {r: x for r, x in old.items() if known.get(r) == x}
        if new != old:
            at[place] = new
            return True
        return False

    def walk(f, final=None):
        known, stack, gone, again = dict(at.get(f, {})), [], False, False
        for kind, s in parsed[f]:
            if kind == "label":
                if not gone:
                    again |= meet((f, s), known)
                known, gone = dict(at.get((f, s), {})), False
            elif kind == "{":
                stack.append((dict(known), gone))
            elif kind == "}":
                before, was = stack.pop()
                known, gone = before if gone else {r: x for r, x in known.items() if before.get(r) == x}, was
            elif kind == ";" and s and not gone:
                if final is not None:
                    m = SHUFB.search(s)
                    if m:
                        final.append(known.get(int(m[3])))
                for t in re.findall(r"\bgoto (\w+)", s):
                    again |= meet((f, t), known)
                d = re.search(r"\bSPU_DIRECT\(ctx, 0x[0-9A-Fa-f]+, (\w+)\)", s)
                if d and d[1] in functions and d[1] not in entered and meet(d[1], known):
                    todo.add(d[1])
                m = SET.match(s)
                if m:
                    k, c = MAKES.match(m[2]), COPY.match(m[2])
                    new = "i" if k and k[1] else "d" if k else "w" if DUP.match(m[2]) else known.get(int(c[1])) if c else constant(m[2], known, pool)
                    known.pop(int(m[1]), None)
                    if new:
                        known[int(m[1])] = new
                if d or re.match(r"return\b|goto |SPU_RET", s):
                    gone = True
                elif passes(s, registers=True):
                    known = {r: x for r, x in known.items() if r >= 80}          # a called function puts those back
            elif kind == ";" and s and final is not None and SHUFB.search(s):
                final.append(None)
        return again

    while todo:
        f = todo.pop()
        if f in at:
            while walk(f):
                pass
    out = {}
    for f, body in functions.items():
        found = []
        walk(f, found)
        for all_of_them in (False, True):
            kinds = iter(found)
            new = [SHUFB.sub(lambda m: (lambda x: (shuffled(m[1], m[2], m[3], x) if all_of_them else m[0]) if isinstance(x, tuple)
                                        else SHUFFLES[x].format(m[1], m[2], m[3]) if x else m[0])(next(kinds)), l) for l in body]
            if not all_of_them:
                out[f] = new
            elif not keep(out[f]):
                out[f] = new
        if next(kinds, 0) != 0:
            raise ValueError(f"{f}: shuffles do not match")
    return out


class wishes:
    """For each item of a function (flow's), what it sets and what it reads, by how much of its result is wanted:
    none[k], word[k], whole[k] = (registers read, those of them read whole). And how single words get to and from the
    local store, in the shapes the compiler has for that:
        turned[k]  a rotation that brings a word of a loaded quadword to the front: (item to read it at, as one word; the
                   quadword's address; the byte in it)
        put[k]     a store of the quadword that is there but for one or two inserted words, halfwords or bytes:
                   [(item of the control, item of the insertion)], stored as just these"""

    def __init__(self, items, uses, passes):
        n = len(items)
        self.items, self.sets, self.op = items, [None] * n, [None] * n
        self.none, self.word, self.whole, self.save = [(0, 0)] * n, [(0, 0)] * n, [(0, 0)] * n, [0] * n
        self.turned, self.put = {}, {}
        self.extra = {}                  # words an item reads on top: for a store further on, or a rotation
        # What is known of the registers on the way from the last label or call:
        self.made = {}                   # -> the load that filled it: (item, address), still there to be read again?
        self.holds = {}                  # -> an address whose quadword it is
        self.ins = {}                    # -> an address, and what was inserted into its quadword
        self.control = {}                # -> the item that made it, of cbd and the like
        self.written = {}                # -> the last item that wrote it
        stack = []
        for k, (kind, s) in enumerate(items):
            if kind == "label":
                self._forget()
            elif kind == "{":
                stack.append([dict(d) for d in self._known()])
                self.none[k] = low(s) | more(s), more(s)
            elif kind == "}":
                was = stack.pop() if stack else None
                last = items[k - 1][1]
                if was and isinstance(last, str) and last.startswith(("SPU_DIRECT", "SPU_RET", "return", "goto ")):
                    self.made, self.holds, self.ins, self.control, self.written = was
                else:
                    self._forget()
            elif kind == "fast":
                self.none[k] = uses[k], uses[k]
                self._forget()
            elif s:
                m = SET.match(s)
                if m:
                    self._set(k, int(m[1]), m[2])
                    if passes(m[2]):
                        self._forget()
                    continue
                w = STORE.match(s)
                if s.startswith("spu_wrch(") or s == "spu_stop(ctx)":
                    self.none[k] = uses[k], 0
                elif s.startswith(("SPU_RET", "SPU_DIRECT", "SPU_NEXT", "goto ", "return")):
                    self.none[k] = uses[k] | s.startswith("SPU_RET("), uses[k] if uses[k] == ALL else 0      # goes to $0
                elif w:
                    self._store(k, w[1], int(w[2]))
                else:
                    self.none[k] = uses[k], uses[k] & ~low(s)
                if passes(s):
                    self._forget()
        for k, regs in self.extra.items():
            for have in (self.none, self.word, self.whole):
                have[k] = have[k][0] | regs, have[k][1]

    def _known(self):
        return self.made, self.holds, self.ins, self.control, self.written

    def _forget(self):
        self.made, self.holds, self.ins, self.control, self.written = {}, {}, {}, {}, {}

    @staticmethod
    def _apart(a, b):
        """Two addresses of the same register's quadwords that cannot be the same one."""
        x, y = (re.match(rf"(ctx->gpr\[\d+\]\._u32\[0\]) \+ ({INT})$", t) for t in (a, b))
        return bool(x and y and x[1] == y[1] and abs(int(x[2], 0) - int(y[2], 0)) >= 16)

    def _reads(self, k, regs):
        self.extra[k] = self.extra.get(k, 0) | regs

    def _store(self, k, at, v):
        self.none[k] = low(at) | 1 << v, 1 << v
        got = self.ins.get(v)
        if got and got[0] == at and len(got[1]) <= 2:
            self.put[k] = got[1]
            self.none[k] = low(at), 0
            for c, i in got[1]:
                self._reads(c, low(self.items[c][1]) | bits(int(x) for x in GPR.findall(SET.match(self.items[c][1])[2])))
                self._reads(i, 1 << int(GPR.findall(SET.match(self.items[i][1])[2])[0]))
        # What was loaded may be what is written here, and is not read again then. The place where a function saves the
        # registers it has to keep is nobody else's.
        saving = v >= 80 and SAVE.match(self.items[k][1])
        self.made = {r: (i, a, there and (self._apart(a, at) or bool(saving) and not low(a) & 2)) for r, (i, a, there) in self.made.items()}
        self.ins = {r: x for r, x in self.ins.items() if x[0] != at}
        self.holds = {r: x for r, x in self.holds.items() if x != at}
        self.holds[v] = at

    def _set(self, k, t, e):
        self.sets[k] = t
        rest = more(e)
        every = low(e) | rest
        self.whole[k] = self.word[k] = every, rest
        o = OP.match(e)
        op, args = (o[1], o[2].split(", ")) if o else (None, [])
        q = [int(x) for x in GPR.findall(e)]
        self.op[k] = op
        fused = base = None
        if op in WISE:
            self.word[k] = every, 0
        elif op in LEFT:
            self.whole[k] = self.word[k] = every, 1 << q[0]
        elif op in RIGHT:
            self.word[k] = every, 0
            self.whole[k] = every, 1 << q[0]
        elif op in RIGHT_BY:
            self.word[k] = every, 0
        elif op in FROM_WORD or op in ("shufb_dup", "ls_read128"):
            self.whole[k] = self.word[k] = every, 0
        elif op in BY_CONSTANT:
            got = []
            for n in (1, 4):
                x = {s for i in range(n) for s in sources(args, i)}
                got.append((low(e) | bits(int(GPR.match(r)[1]) for r, _ in x), bits(int(GPR.match(r)[1]) for r, i in x if i)))
            self.word[k], self.whole[k] = got
        elif op == "rdch":
            self.none[k] = every, 0
        elif op == "shufb_ins":
            self.whole[k] = self.word[k] = every, 1 << q[1] | 1 << q[2]
            if q[2] in self.control:
                base = self.ins.get(q[1]) or q[1] in self.holds and (self.holds[q[1]], [])
                base = base and (base[0], base[1] + [(self.control[q[2]], k)])
        elif op in ("shlqbyi", "rotqbyi"):
            n = int(args[1], 0) & (31 if op == "shlqbyi" else 15)
            if not n:
                self.word[k] = every, 0
            elif q[0] in self.made and n < 13:
                fused = self.made[q[0]][:2] + (str(n),)
                self._reads(fused[0], low(fused[1]))
                self.word[k] = 0, 0
        if op == "rotqby" and q[0] in self.made and q[1] != q[0]:
            at, addr, there = self.made[q[0]]
            count = f"ctx->gpr[{q[1]}]._u32[0]"
            if self.written.get(q[1], -1) < at:             # the count was there when the quadword was loaded
                fused = at, addr, count
                self._reads(at, low(addr) | 1 << q[1])
                self.word[k] = 0, 0
            elif there:
                fused = k, addr, count
                self.word[k] = low(addr) | 1 << q[1], 0
        if fused:
            self.turned[k] = fused
        # Forget what this overwrites.
        bit = 1 << t
        self.made = {r: (i, a, there and not low(a) & bit) for r, (i, a, there) in self.made.items() if r != t}
        self.holds = {r: a for r, a in self.holds.items() if r != t and not low(a) & bit}
        self.ins = {r: x for r, x in self.ins.items() if r != t and not low(x[0]) & bit}
        self.control.pop(t, None)
        self.written[t] = k
        if base and not low(base[0]) & bit:
            self.ins[t] = base
        if MAKES.match(e) and not MAKES.match(e)[2]:
            self.control[t] = k
        if op == "ls_read128":
            at = LOAD.match(e)[1]
            self.made[t] = k, at, not low(at) & bit
            if not low(at) & bit:
                self.holds[t] = at


FLOATS = {"fa", "fs", "fm", "fma", "fms", "fnms"}
BLANK = (0, 0, 0, 0)


def flat(read, whole):
    return read, whole, whole, whole


def wants(w, items, k, m):
    """The words that item k reads, if those of m are wanted of its result: for each of the four, a set of registers."""
    a, b, c, d = flat(*w.none[k])
    if not m:
        return a, b, c, d
    e, op = SET.match(items[k][1])[2], w.op[k]
    args = OP.match(e)
    args = args[2].split(", ") if args else []
    if op in WISE:
        r, first = more(e), low(e)
        return a | first | (r if m & 1 else 0), b | (r if m & 2 else 0), c | (r if m & 4 else 0), d | (r if m & 8 else 0)
    if op in ("rotqbyi", "shlqbyi") and GPR.match(args[0]):
        by, left = int(args[1], 0) & (15 if op == "rotqbyi" else 31), op == "shlqbyi"
        r, x = 1 << int(GPR.match(args[0])[1]), [a, b, c, d]
        for i in range(4):
            if m >> i & 1:
                for j in {i + by // 4, i + (by + 3) // 4}:
                    if j < 4 or not left:
                        x[j & 3] |= r
        return tuple(x)
    if op == "shufb_dup":
        return a | low(e) | more(e), b, c, d
    if op in BY_CONSTANT:
        x = [a, b, c, d]
        for i in range(4):
            if m >> i & 1:
                for r, j in sources(args, i):
                    x[j] |= 1 << int(GPR.match(r)[1])
        return tuple(x)
    x = flat(*w.whole[k])
    return a | x[0], b | x[1], c | x[2], d | x[3]


def follow(g, bound, state, starts, ret):
    """Which of the four words of every register somebody reads, before each item of one body: into state, a list of
    four sets each, from the end backwards. bound: what is known already, item by item (level(), flattened); starts: of the
    functions it calls and goes on to; ret: after it returns. Gives {item: the words read of its result} for the float operations."""
    w, items = g.w, g.items
    got, again = {}, True
    while again:
        again = False
        for k in range(len(items) - 1, -1, -1):
            to = g.calls[k] or g.goes[k]
            if to or g.back[k]:
                x = starts.get(to, bound[k]) if to else ret
            elif g.calls[k] is not None or g.jumps[k] or w.none[k][0] == ALL:
                x = bound[k]
            else:
                a = b = c = d = 0
                for t in g.next[k]:
                    x = state[t]
                    a |= x[0]; b |= x[1]; c |= x[2]; d |= x[3]
                t = w.sets[k]
                if t is not None:
                    m = a >> t & 1 | (b >> t & 1) << 1 | (c >> t & 1) << 2 | (d >> t & 1) << 3
                    if w.op[k] in FLOATS:
                        got[k] = m
                    r = ~(1 << t)
                    a &= r; b &= r; c &= r; d &= r
                    x = g.wants.get((k, m)) or g.wants.setdefault((k, m), wants(w, items, k, m))
                else:
                    r = w.save[k]
                    x = flat(w.none[k][0] | r, w.none[k][1] | r)
                x = a | x[0], b | x[1], c | x[2], d | x[3]
            n = bound[k]
            x = x[0] & n[0], x[1] & n[1], x[2] & n[2], x[3] & n[3]
            if x != state[k]:
                state[k] = x
                again = True
    return got


def level(state, ret):
    """(registers read, those of them read whole), given the same after a return from here."""
    word, whole, pass_, aword, awhole = state
    return word | aword | pass_ & ret[0], whole | awhole | pass_ & ret[1]


def left_out(words, at, links, entries):
    """The functions (their addresses) that code which the lift has left out, and the interpreter runs, calls or goes on
    to. words: the image; at: the functions' addresses; links: where the lifted calls return to; entries: addresses that
    the program mentions."""
    found, seen = set(), set()

    def target(a, w):
        n = (w >> 7 & 0xFFFF) << 2
        return (n if w >> 23 in (0x60, 0x62) else a + (n ^ 0x20000) - 0x20000) & 0x3FFFF

    for a, w in words.items():
        if w >> 23 in (0x66, 0x62) and a + 4 not in links and target(a, w) in at:           # brsl, brasl
            found.add(target(a, w))
    lo, hi = min(at), max(at)
    todo = [x for x in entries if lo < x < hi and x & 3 == 0 and x not in at]
    while todo:
        a = todo.pop()
        while a in words and a not in seen:
            if a in at:
                found.add(a)
                break
            seen.add(a)
            w = words[a]
            op = w >> 23
            if op in (0x64, 0x60):                      # br, bra
                a = target(a, w)
                continue
            if op in (0x40, 0x42, 0x44, 0x46, 0x66, 0x62):          # brz, brnz, brhz, brhnz, and the calls
                todo.append(target(a, w))
            if w >> 21 in (0x1A8, 0x1AA, 0):            # bi, iret, stop
                break
            a += 4
    return found


class analysis:
    def __init__(self, functions, words, flow, itemize, switches, closed, fixed=False):
        """functions: {name: lines}; words: the module's image {address: word} or None; fixed: only its own code can
        have the address of one of its functions, as a constant (not so for code that is moved about)."""
        self.flow, self.itemize = flow, itemize
        self.graphs = {f: self.graph(itemize(b)) for f, b in functions.items()}
        self.closed = closed
        at = {int(f.rsplit("_", 1)[1], 16): f for f in functions}
        self.tables, tabled, holes, bases = switches     # bases: where the tables are, which the lift may take for code
        users = collections.defaultdict(set)
        for f, g in self.graphs.items():
            for t in g.goes + g.calls:
                if t:
                    users[t].add(f)
        named = set(users)
        for f, ts in self.tables.items():
            for t in ts:
                users[t].add(f)
        self.holes = holes                       # functions whose switch has an entry that is no function
        # Where calls come back to: the code there has a function of its own, for a return through the dispatcher.
        back = collections.defaultdict(set)
        pointed = set()
        for f, body in functions.items():
            text = "\n".join(body)
            for x, y in AFTER.findall(text):
                t = at.get(int(x or y, 0) & 0x3FFFF)
                if t:
                    back[t].add(f)
            straight = {t for t in self.graphs[f].goes if t}
            for x in ADDRESS.findall(text) + re.findall(r"spu_iohl\([^,]*, (0x[0-9A-Fa-f]+|\d+)\)", text):
                t = at.get(int(x, 0) & 0x3FFFF)
                if t and t not in straight and int(x, 0) & 0x3FFFF not in bases:
                    pointed.add(t)
        # Words of the image that are a function's address, other than those of the tables of resolved switches.
        count = collections.Counter(w for w in (words or {}).values() if w in at)
        imaged = {at[w] for w, n in count.items() if n > len(tabled.get(at[w], ()))}
        to = {t for ts in self.tables.values() for t in ts}
        lost = set(functions) - named - set(back) - to - {at.get(b) for b in bases}      # nobody goes there in so many words
        texts = "\n".join("\n".join(b) for b in functions.values())
        inside = {int(x, 0) & 0x3FFFF for x in ADDRESS.findall(texts)} | set((words or {}).values())
        unlifted = {at[t] for t in left_out(words or {}, at, {int(x or y, 0) & 0x3FFFF for x, y in AFTER.findall(texts)}, inside)}
        self.listed = imaged | pointed | lost
        called = {t for g in self.graphs.values() for t in g.calls if t}
        if not words:
            self.opened = set(functions)
        elif closed:
            # From outside: the start, or for a job (loaded at 0x4000) where its header says, which its name has.
            e = re.match(r"jobmod_\w+_e([0-9A-F]+)_spu_func_", next(iter(functions)))
            e = e and at.get(0x4000 + int(e[1], 16))
            if e:
                lost.discard(at[min(at)])                # its header
                self.listed = imaged | pointed | lost
            self.opened = {e} if e else {at[min(at)]} | self.listed
        else:
            self.opened = self.listed | called
        self.opened |= unlifted
        self.listed |= self.opened
        for t, fs in back.items():
            users[t] |= fs
        self.after = collections.defaultdict(set)
        for t, fs in back.items():
            if t not in self.listed:
                for f in fs:
                    self.after[f].add(t)
        # A kept register stored on the stack that still has what it had when the function was called: that is saving the
        # caller's value, and asks for as much of it as the caller does. Whoever goes on to a function that is called
        # elsewhere does so in place of a call, with everything put back.
        entries = called | self.listed - set(back)
        entry = {f: (KEPT | 1, 0, {}) if f in entries else (0, None, {}) if f in self.listed else None for f in functions}
        todo = {f for f in functions if entry[f]}
        while todo:
            f = todo.pop()
            g = self.graphs[f]
            for k, x in enumerate(self.through(g, entry[f])):
                to = [g.goes[k]] if g.goes[k] else self.tables.get(f) or self.listed if g.jumps[k] else self.after[f] if g.calls[k] is not None else ()
                for t in to if x else ():
                    if t in entry and t not in entries:
                        n = self.both(entry[t], x)
                        if n != entry[t]:
                            entry[t] = n
                            todo.add(t)
        for f, g in self.graphs.items():
            g.saves(entry[f] or (0, None, {}))
        self.jumped = 0, 0
        self.starts = {f: NOTHING for f in functions}
        self.ret = {f: (ABI, ABI) if f in self.opened else (0, 0) for f in functions}
        self.run(users)
        self.fourths(users, set(self.listed) | self.opened | set(back) | {t for ts in self.tables.values() for t in ts})

    def fourths(self, users, fixed):
        """The same by all four words, for the transfers whose target is known: a vector of three has something in its fourth
        that nobody looks at, and the float operations take the slow path for it if they are not told (spu_fm_l). fixed:
        functions that somebody may return from to a place unknown here; those keep what run() found."""
        self.starts4 = {}
        self.ret4 = {f: flat(*self.ret[f]) if f in fixed else BLANK for f in self.graphs}
        state = {f: [BLANK] * (len(g.items) + 1) for f, g in self.graphs.items()}
        bound = {f: [flat(*level(x, self.ret[f])) for x in g.before5] for f, g in self.graphs.items()}
        self.starts4 = {f: BLANK for f in self.graphs}
        todo, waiting = collections.deque(self.graphs), set(self.graphs)

        def push(fs):
            for f in fs:
                if f not in waiting:
                    waiting.add(f)
                    todo.append(f)

        def returns(f, x):
            old = self.ret4.get(f)
            if old is not None and f not in fixed:
                n = tuple(a | b for a, b in zip(old, x))
                if n != old:
                    self.ret4[f] = n
                    push((f,))

        while todo:
            f = todo.popleft()
            waiting.discard(f)
            g, s = self.graphs[f], state[f]
            if not g.items:
                continue
            follow(g, bound[f], s, self.starts4, self.ret4[f])
            if s[0] != self.starts4[f]:
                self.starts4[f] = s[0]
                push(users.get(f, ()))
            for k in range(len(g.items)):
                if g.goes[k]:
                    returns(g.goes[k], self.ret4[f])
                elif g.calls[k]:
                    x = BLANK
                    for t in g.next[k]:
                        x = tuple(a | b for a, b in zip(x, s[t]))
                    returns(g.calls[k], x)
            for t in self.after.get(f, ()):
                returns(t, self.ret4[f])

    def lanes(self, g, before, own):
        """{item: the words of its result that somebody reads, as four bits} for the float operations of one body (of()'s),
        where it is not all four."""
        ret = BLANK
        for f in own:
            ret = tuple(a | b for a, b in zip(ret, self.ret4[f]))
        got = follow(g, [flat(*x) for x in before], [BLANK] * (len(g.items) + 1), self.starts4, ret)
        return {k: m for k, m in got.items() if m != 15}

    def graph(self, items):
        g = self.flow(items)
        w = g.w = wishes(items, g.uses, g.passes)
        for k, (kind, s) in enumerate(items):
            if g.calls[k] is not None:
                w.none[k] = low(s) | w.extra.get(k, 0), 0
            if g.jumps[k]:
                to = next((x for kind, x in items[max(0, k - 4):k + 1][::-1] if isinstance(x, str) and x.startswith("ctx->pc = ")), "")
                w.none[k] = (0, 0) if re.match(r"ctx->pc = ctx->gpr\[\d+\]\._u32\[0\]$", to) else (ALL, ALL)
        g.before5 = [NOTHING] * len(items)
        g.saves = lambda regs: self.saves(g, regs)
        g.entry = 0, None, {}
        g.wants = {}
        return g

    @staticmethod
    def both(a, b):
        """What holds on two ways to a place."""
        return b if a is None else (a[0] & b[0], a[1] if a[1] == b[1] else None, {r: x for r, x in a[2].items() if b[2].get(r) == x})

    @classmethod
    def through(cls, g, entry):
        """For each item, None if nothing gets there, or what holds on every way there: (registers that have what the
        caller left in them, how far $1 is from where it was, {such a register: its place on the stack from there})."""
        have = [None] * len(g.items)
        if not have:
            return have
        have[0], todo = entry, [0]
        while todo:
            k = todo.pop()
            regs, sp, slots = have[k]
            kind, s = g.items[k]
            t = g.w.sets[k]
            if kind == "fast":
                regs &= ~bits(s[1])
            elif t is not None:
                regs &= ~(1 << t)
                e = SET.match(s)[2]
                if t == 1:
                    m = re.match(rf"spu_ai\(ctx->gpr\[1\], ({INT})\)$", e)
                    sp = sp + int(m[1], 0) if m and sp is not None else None
                elif sp is not None and t in slots:
                    m = re.match(rf"spu_ls_read128\(ctx, ctx->gpr\[1\]\._u32\[0\] \+ ({INT})\)$", e)
                    if m and slots[t] == sp + int(m[1], 0):
                        regs |= 1 << t
            elif kind == ";" and s and sp is not None:
                m = re.match(rf"spu_ls_write128\(ctx, ctx->gpr\[1\]\._u32\[0\] \+ ({INT}), ctx->gpr\[(\d+)\]\)$", s)
                if m:
                    at = sp + int(m[1], 0)
                    slots = {r: x for r, x in slots.items() if x != at}
                    if regs >> int(m[2]) & 1:
                        slots[int(m[2])] = at
            x = regs, sp, slots
            for n in g.next[k]:
                y = cls.both(have[n], x)
                if y != have[n]:
                    have[n] = y
                    todo.append(n)
        return have

    @classmethod
    def saves(cls, g, entry):
        g.entry = entry
        for k, x in enumerate(cls.through(g, entry)):
            kind, s = g.items[k]
            w = SAVE.match(s) if kind == ";" and s and x else None
            if w and k not in g.w.put and x[0] & 1 and w[1] == "0":
                g.w.none[k] = g.w.none[k][0], 0          # the link: nobody looks at the rest of it
            elif w and k not in g.w.put and x[0] >> int(w[1]) & 1:
                r = 1 << int(w[1])
                g.w.none[k] = g.w.none[k][0] & ~r, 0
                g.w.save[k] = r

    def handed(self, jump=False):
        """What a call through a pointer reads: the arguments, whole, as jobs call the job manager's functions too. No
        other that a called function reads can have been meant for it: what it stores of the kept ones is saves, and the
        rest are places that are no functions, whose address happens to stand somewhere. A jump may go on to the middle
        of a function, with registers of its own."""
        return tuple(x & ~FIRST for x in self.jumped) if self.closed and jump else (HANDED, HANDED) if self.closed else (ARGS, ARGS)

    def solve(self, g, name, ret, tables, returns=None, far=None, here=False):
        """The state before every item of g; ret: what is read after it returns. True if the first one has grown.
        here: for writing this function. One that it goes on to, and that others come to as well, may load a register by as
        much as those need it. This one then stores as much, for the load to find it in one piece; those before it need not know."""
        b, w = g.before5, g.w
        first, again = b[0] if b else None, True
        jumped = {k: tables.get(g.inside[k] or name) for k, j in enumerate(g.jumps) if j}
        pword, pwhole = self.handed()
        jword, jwhole = self.handed(True)
        while again:
            again = False
            for k in range(len(b) - 1, -1, -1):
                a = c = p = d = e = 0
                for t in g.next[k]:
                    x = b[t]
                    a |= x[0]; c |= x[1]; p |= x[2]; d |= x[3]; e |= x[4]
                call = g.calls[k]
                if call is not None:
                    if call:
                        if returns:
                            returns(call, a | d & 8 | p & ret[0], c | e & 8 | p & ret[1])
                        x = self.starts.get(call) or (ALL, ALL, ALL, 0, 0)
                        a, c, p, d, e = x[0] | a & x[2], x[1] | c & x[2], p & x[2], x[3] | d & x[2], x[4] | e & x[2]
                    else:
                        if far:
                            far(a | d & 8 | p & ret[0], c | e & 8 | p & ret[1])
                        keeps = KEPT | FIRST
                        a, c, p, d, e = FIRST | a & keeps, 2 | c & keeps, p & keeps, pword | d & keeps, pwhole | e & keeps
                t = w.sets[k]
                if t is not None:
                    want = level((a, c, p, d, e), ret)
                    r = ~(1 << t)
                    a &= r; c &= r; p &= r; d &= r; e &= r
                    x = w.whole[k] if want[1] >> t & 1 else w.word[k] if want[0] >> t & 1 else w.none[k]
                    a |= x[0] | w.none[k][0]; c |= x[1]
                else:
                    a |= w.none[k][0]; c |= w.none[k][1]; p |= w.save[k]
                if g.goes[k]:
                    x = self.starts.get(g.goes[k]) or (ALL, ALL, 0, 0, 0)
                    y = self.ret.get(g.goes[k], (0, 0)) if here else (0, 0)
                    a |= x[0] | x[2] & y[0]; c |= x[1] | x[2] & y[1]; p |= x[2]; d |= x[3]; e |= x[4]
                    if returns:
                        returns(g.goes[k], *ret)
                elif g.back[k]:
                    p |= ALL
                elif g.jumps[k]:
                    if jumped[k]:
                        for t in jumped[k]:
                            x, y = self.starts[t], self.ret[t] if here else (0, 0)
                            a |= x[0] | x[2] & y[0]; c |= x[1] | x[2] & y[1]; p |= x[2]; d |= x[3]; e |= x[4]
                            if returns:
                                returns(t, *ret)
                    if not jumped[k] or (g.inside[k] or name) in self.holes:
                        a |= FIRST | jword; c |= 2 | jwhole; p |= ALL      # not only arguments: it may be a switch
                        if not self.closed or jumped[k]:
                            a |= ALL; c |= ALL
                        if returns:
                            for t in self.listed:
                                returns(t, *ret)
                a |= c; d |= e
                x = b[k]
                n = x[0] | a, x[1] | c, x[2] | p, x[3] | d, x[4] | e
                if n != x:
                    b[k] = n
                    again = True
        return bool(b) and b[0] != first

    def run(self, users):
        todo, waiting = collections.deque(self.graphs), set(self.graphs)
        far = [(0, 0), None]
        pointers = [f for f, g in self.graphs.items() if any(g.jumps) and (f not in self.tables or f in self.holes)]

        def push(fs):
            for f in fs:
                if f not in waiting:
                    waiting.add(f)
                    todo.append(f)

        def returns(f, word, whole):
            if f in self.ret:
                x = self.ret[f]
                n = x[0] | word | whole, x[1] | whole
                if n != x:
                    self.ret[f] = n
                    push((f,))
                    push(users.get(f, ()))

        def beyond(word, whole):
            far[0] = far[0][0] | word | whole, far[0][1] | whole

        while todo:
            f = todo.popleft()
            waiting.discard(f)
            g = self.graphs[f]
            if self.solve(g, f, self.ret[f], self.tables, returns, beyond):
                self.starts[f] = g.before5[0]
                push(users.get(f, ()))
                if f in self.listed:
                    x = self.starts[f]
                    n = self.jumped[0] | x[0] | x[3], self.jumped[1] | x[1] | x[4]
                    if n != self.jumped:
                        self.jumped = n
                        push(pointers)
            if far[0] != far[1]:
                far[1] = far[0]
                for t in self.listed:
                    returns(t, *far[0])
            for t in self.after.get(f, ()):
                returns(t, *self.ret[f])

    def of(self, items, own):
        """(graph, [(read, read whole) before each item], [the same after it]) for one body, which may have the code of
        several functions in it (`own`), entered as the first."""
        ret = 0, 0
        for f in own:
            ret = ret[0] | self.ret[f][0], ret[1] | self.ret[f][1]
        g = self.graph(items)
        g.saves(self.graphs[own[0]].entry)
        tables = {k: v for f, v in self.tables.items() for k in (f, f.rsplit("_", 1)[1])}
        self.holes = self.holes | {f.rsplit("_", 1)[1] for f in self.holes}
        self.solve(g, own[0], ret, tables, here=True)
        before = [level(x, ret) for x in g.before5]
        after = []
        for k in range(len(items)):
            a = c = 0
            for t in g.next[k]:
                a |= before[t][0]
                c |= before[t][1]
            after.append((a, c))
        return g, before, after
