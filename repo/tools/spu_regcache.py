#!/usr/bin/env python3
"""Rewrite a lifted spu_recomp.c so each function keeps its registers in locals.

  spu_regcache.py <in.c> <out.c>

ctx->gpr[n] becomes a local gN, loaded on entry. Before any statement that lets
other code see the context (a transfer, a call, a return, a channel operation
that can run other code) the registers written so far are stored back; after a
call that returns, every register the function uses is loaded again. The rest is
the compiler's: loads and stores nobody needs disappear.

The lifter cuts code at every branch target, so a loop is usually a ring of small
functions that tail-call each other, storing and loading the registers at every
step. merge() puts such a ring into the function it is entered through and turns
the tail calls inside it into gotos; every other member keeps its own function
too, for whoever branches there directly.

The input must be the lifter's own output. Anything unexpected is an error, not
a guess.
"""
import hashlib
import collections
import os
import re
import sys
from pathlib import Path

import spu_lanes
from spu_lanes import MORE, OP, SET, STORE

GPR = re.compile(r"ctx->gpr\[(\d+)\]")
HEAD = re.compile(r"^(?:static )?void \w+\(spu_context\* ?ctx\) \{$")
LABEL = re.compile(r"^\s*((?:loc|in)_\w+):\s*;?\s*$")
WRITE = re.compile(r"^\s*(?:u?int\d+_t \w+ = [^;]*; *)?ctx->gpr\[(\d+)\] = ")
# Channel writes that only latch a value: they neither read registers nor block.
LATCH = re.compile(r"\bspu_wrch\(ctx, MFC_(?:LSA|EAL|EAH|Size|TagID|WrTagMask), ")
# The commands themselves, and the reads of plain fields, look at no register either (in the modules of LIVE: their
# interrupts are taken at transfers).
COMMAND = re.compile(r"\bspu_wrch\(ctx, MFC_(?:Cmd|WrTagUpdate), |\bspu_rdch\(ctx, MFC_(?:RdTagStat|RdAtomicStat)\)")
# Return to the caller without having changed a register.
KEEPS = ("spu_wrch", "spu_rdch", "spu_rchcnt", "SPU_RC_JUMP")
PASSES = re.compile(r"\b(\w+)\(ctx(?= *[,)])")
LS = ("spu_ls_read128", "spu_ls_write128")

# Loops spu_regcache.h has a faster equivalent for, by the hash of the lifted
# body with its own addresses taken out: the call goes in ahead of the loop.
FAST = {
    "87d99633fe956fe6": "spu_rc_biquad4(ls_, &g15, &g16, &g17, &g18, &g19, g20, g21, g22);",
}


# The same, by function of a loop's ring, for code that goes in at the top of the function (spu_fast_cull.h, spu_fast_dxt.h, spu_fast_squash.h, spu_fast_rush.h):
# (code, registers it writes, function it may go on to). With a function to go on to it is used only in a merged ring.
FAST_AT = {
    "29150d494d43f4d2": ("if (g81._u32[0] == 0 && spu_fc_spheres(ls_, g83._u32[0], g82._u32[0], g80._u32[0], g84._u32[0], g85._u32[0])) { "
                         "g9 = spu_rc_ls_read(ls_, g82._u32[0] + 0x110); g81 = g9; g8 = spu_ceqi(g81, 0); g26 = spu_clgt(g9, g81); goto NEXT; }",
                         (8, 9, 26, 81), "000092E8"),
    "65d3690b5dc07f3d": ("spu_fc_compact(ls_, g4, g5, g6, g8, g12, g13, &g2, &g16, &g14, &g15, &g11);", (2, 11, 14, 15, 16), None),
    "67ffe615b9505d1e": ("spu_fc_boxes(ls_, g24._u32[0], g38._u32[0], g25._u32[0], g21._u32[0], g18._u32[0], g22._u32[0], g23._u32[0], "
                         "&g17, &g19, &g20);", (17, 19, 20), None),
    "ca9e3ea8ea7c22bb": ("spu_fc_place(ls_, g24._u32[0], g31._u32[0] + g30._u32[0], g33._u32[0], g21._u32[0], g25._u32[0], "
                         "g26, g34, g37, g36, g32, g29, g28, g27, &g22, &g23);", (22, 23), None),
    "332dca98045d9169": ("if (spu_fc_plane(ls_, g3._u32[0], g4._u32[0], g5._u32[0], g6._u32[0], g7._u32[0], g8._u32[0])) { SPU_RET(ctx); }", (), None),
    "c5b0603df06f0616": ("if (g81._u32[0] == 1) { const uint32_t k = spu_fc_six(ls_, g80._u32[0]); if (k) g81 = spu_il(k); }", (81,), None),
    "e32d8f5cbd473fe0": ("if (g82._u32[0] == 0) { const uint32_t k = spu_fc_most(ls_, g83._u32[0], g81._u32[0], g84._u32[0], g85._u32[0]); "
                         "if (k) { g82 = spu_il(k); g80 = spu_a(g81, spu_il(16u * k)); g4 = spu_il(-1); } }", (4, 80, 82), None),
    "804f6f52c91899e0": ("spu_fc_lod(ls_, g13._u32[0], g18._u32[0], g21._u32[0], g24._u32[0], g25._u32[0], g26._u32[0], g27._u32[0], &g23, &g2, &g7, &g8);",
                         (2, 7, 8, 23), None),
    "ae8654634140c311": ("spu_fc_fade(ls_, g20._u32[0], g18._u32[0], g17._u32[0], g19._u32[0], g21._u32[0], g25._u32[0], g26._u32[0], g27._u32[0], g29._u32[0], "
                         "g30._u32[0], g31, g32, &g16, &g23, &g28);", (16, 23, 28), None),
    "79f297dce11f2c4e": ("spu_fc_occluders(ls_, g20._u32[0], g94._u32[0], &g19, &g17);", (17, 19), None),
    "b64fe9f21ebbaae6": ("if (spu_fc_axes(ls_, g3._u32[0], g4._u32[0])) { SPU_RET(ctx); }", (), None),
    "be2ec0f01d4f4f1f": ("{ const uint32_t k = spu_fc_ready(ls_, g28._u32[0], g4._u32[0], g25._u32[0], g27._u32[0], g19._u32[0], g5._u32[0], g15._u32[0]); "
                         "if (k) { g27 = spu_a(g27, spu_il(k)); g28 = spu_a(g28, spu_il(8u * k)); g4 = spu_a(g4, spu_il(8u * k)); g19 = spu_cgt(g25, g27); } }",
                         (4, 19, 27, 28), None),
    # The texture blending job (spu_fast_dxt.h).
    "57a3017dbdb2c75c": ("if (spu_fd_range(ls_, g3._u32[0], g4._u32[0], g5._u32[0])) { SPU_RET(ctx); }", (), None),
    "65f57a6364e14641": ("if (spu_fd_unpack(ls_, g1, g3._u32[0], g4._u32[0], 0x54F0u)) { SPU_RET(ctx); }", (), None),
    "82702d03cd683ec2": ("if (spu_fd_pick(ls_, g3._u32[0], g4._u32[0], g5._u32[0], &ctx->gpr[3])) { SPU_RET(ctx); }", (), None),
    "68016e0c52ef440b": ("{ const uint32_t k = spu_fd_blend(ls_, g1._u32[0], g2._u32[0], g8._u32[0], g80._u32[0], g83._u32[0], spu_a(g82, spu_sfi(g81, 0))._u32[0]); "
                         "if (k) { g2 = spu_a(g2, spu_il(8 * k)); g8 = spu_a(g8, spu_il(8 * k)); g80 = spu_a(g80, spu_il(8 * k)); g81 = spu_a(g81, spu_il(k)); } }",
                         (2, 8, 80, 81), None),
    # The grass and rubbish job (spu_fast_squash.h).
    "2e42f53ce013c299": ("{ const uint32_t n = spu_a(g84, spu_sfi(g82, 0))._u32[0]; const uint32_t k = spu_fs_squash(ls_, g1._u32[0], g80._u32[0], g81._u32[0], n, "
                         "g89._u32[0], g83, g85, g87, g86, g88, g91._u32[0], g90); if (k && k == n) { spu_fs_leave(ls_, ctx->gpr, g1); SPU_RET(ctx); } "
                         "if (k) { g80 = spu_a(g80, spu_il(16 * k)); g81 = spu_a(g81, spu_il(16 * k)); g82 = spu_a(g82, spu_il(k)); } }", (80, 81, 82), None),
    # The dust and rubbish round the camera (spu_fast_rush.h).
    "b5dd7d27afc5b6f6": ("{ const uint32_t k = spu_fr_rush(ls_, g1._u32[0], g80._u32[0], g81._u32[0], g82._u32[0], g83._u32[0], g84._u32[0], g85._u32[0], g91._u32[0]); "
                         "if (k) { g80 = spu_a(g80, spu_il(32 * k)); g81 = spu_a(g81, spu_il(k)); } }", (80, 81), None),
    # The emitters' random numbers from their seed (spu_fast_rush.h).
    "89975b34440798a4": ("{ const uint32_t k = spu_fr_seed(ls_, g45._u32[0], g9._u32[0], g27._u32[0], g10._u32[0], g11._u32[0]); "
                         "if (k) { g27 = spu_ai(g27, (int32_t)k); g9 = g27; } }", (9, 27), None),
    "a05528fe7dd3558c": ("spu_fc_apart(ls_, g46._u32[0], g47._u32[0], g49._u32[0], g50._u32[0], g52._u32[0], &g45, &g51, &g48);", (45, 48, 51), None),
    # Unpacking a block of the game's files (spu_fast_inflate.h): all of it here, or none.
    "7c819d1b57d5dc3b": ("if (spu_fast_inflate(ls_, g3._u32[0], g4._u32[0], g5._u32[0], g6._u32[0])) { ctx->gpr[3] = spu_il(0); SPU_RET(ctx); }", (), None),
    # The job manager (spu_fast_wws.h): no buffer for this entry now; a mask of kilobytes; is a DMA through; its interrupt stub.
    "6ed7296962a72095": ("if (spu_fw_none(ls_, g15._u32[0], g15._u32[1], g21._u32[0], g11._u32[0], g25._u32[0], g26._u32[0], g24._u32[0], g23._u32[0], g9._u32[0])) "
                         "{ SPU_RC_ON(ctx, 0x22C8, pm_wwsjob_spu_func_000022C8); }", (), None),
    "5e1f8d4dd5646313": ("if (spu_fw_mask(g3._u32[0], g4._u32[0], &ctx->gpr[3], &ctx->gpr[4])) { SPU_RET_REG(ctx, 5); }", (), None),
    "52703e44dd852a85": ("if (__builtin_expect(g_ps3_jr <= 0, 1)) { ctx->mfc_tag_mask = g3._u32[0]; spu_mfc_tag_update(ctx, 0); "
                         "const u128 is = spu_make_preferred_u32(ctx->mfc_tag_status); ctx->gpr[3] = spu_ceq(is, g3); ctx->gpr[74] = is; SPU_RET_REG(ctx, 4); }", (), None),
    "1b5d100b0b2f7467": ("if (spu_fw_stub(ctx)) { SPU_RET_REG(ctx, 79); }", (), None),
    # MultiStream's mixer (spu_fast_sound.h): a voice at its pitch, all turns of 16 samples but the last.
    "4776eb09507cac1e": ("{ const uint32_t k = spu_fx_pitch(ls_, g81._u32[0], g82._u32[0], g66._u32[0], (int32_t)(g72._u32[0] - g71._u32[0]), &g70, &g69, &g68, &g67, "
                         "g60, g61, g62, g63, g64, g65); if (k) { g66 = spu_ai(g66, (int32_t)(64 * k)); g71 = spu_ai(g71, (int32_t)k); } }", (66, 67, 68, 69, 70, 71), None),
    # The hierarchy job (spu_fast_hier.h): the parts up to the next eight; a line into the job's cache; its lines back to memory.
    "0941853ead0bb694": ("{ const uint32_t k = spu_fh_walk(ctx, ls_, g1._u32[0], g90._u32[0], g85._u32[0], g96._u32[0], g97._u32[0], g93._u32[0], g94._u32[0], g98._u32[0], "
                         "g105._u32[0], g106._u32[0], g108._u32[0], g100._u32[0], g107._u32[0] + g109._u32[0], g110, g91, g99, g101, g102, g103, g104); "
                         "if (k) { g93 = spu_ai(g93, (int32_t)(64 * k)); g94 = spu_ai(g94, (int32_t)(64 * k)); g96 = spu_ai(g96, (int32_t)k); "
                         "g97 = spu_ai(g97, (int32_t)(4 * k)); g107 = spu_ai(g107, (int32_t)(16 * k)); } }", (93, 94, 96, 97, 107), None),
    "3411ab4e363fb980": ("if (spu_fh_is_flush(__func__) && !ctx->irq_saved) { spu_fh_flush(ctx, ls_, g3._u32[0]); SPU_RET(ctx); }", (), None),
    **{key: ("if (!SPU_FH_NONE && !ctx->irq_saved) { const uint32_t at = spu_fh_fetch(ctx, ls_, g3._u32[0], g4._u32[0], g5._u32[0], g6._u32[0], g7._u32[0], %s); "
             "ctx->gpr[3] = spu_ila(at); SPU_RET(ctx); }" % table, (), None)
       for key, table in (("e9e427ee8b06f0d2", "0x5F20u"), ("5a080e9b5b1d715c", "0x18E00u"), ("12a9821b7dff46ed", "0x15DE0u"), ("568ca43ab870f9f5", "0xB8D0u"))},
}


if os.environ.get("SPU_RC_NOFAST"):
    FAST_AT = {}


# `ila $2, next; bid/bie $2`: how the job libraries turn interrupts off and on.
# The target is a constant, but the lift sends it through the indirect dispatcher.
SWITCH = re.compile(r"^(\s*)ctx->int_enable = ([01]); ctx->pc = ctx->gpr\[(\d+)\]\._u32\[0\]; "
                    r"g_spu_trampoline_fn = spu_indirect_branch; return;$")
ILA = re.compile(r"^\s*ctx->gpr\[(\d+)\] = spu_ila\((0x[0-9A-Fa-f]+|\d+)\);$")
PLAIN = re.compile(r"^\s*(?:ctx->gpr\[\d+\] = (?:spu_(?!rdch|rchcnt)\w+)\([^;{}]*\);|spu_ls_write128\(ctx, [^;{}]*\);|/\*[^*]*\*/;?|)\s*$")


def static_switches(lines, functions):
    """Branch straight to the function when the target register is a constant set
    just above. bie with registers saved for an interrupt return keeps the
    dispatcher: only it completes an iret (spu_irq_regs_maybe_restore)."""
    for i, line in enumerate(lines):
        m = SWITCH.match(line)
        if not m:
            continue
        for j in range(i - 1, max(i - 40, -1), -1):
            a = ILA.match(lines[j])
            if a and a[1] == m[3]:
                pc = int(a[2], 0) & 0x3FFFF
                fn = functions.get(pc)
                if fn and pc & 3 == 0:
                    slow = f"if (ctx->irq_saved) {{ {line.strip()} }} " if m[2] == "1" else ""
                    lines[i] = f"{m[1]}{slow}ctx->int_enable = {m[2]}; {{ SPU_DIRECT(ctx, 0x{pc:X}, {fn}); }}"
                break
            if not PLAIN.match(lines[j]) or f"ctx->gpr[{m[3]}] = " in lines[j]:
                break


JUMP = re.compile(r"(?<!int_enable = [01]; )(ctx->pc = ctx->gpr\[\d+\]\._u32\[0\];) (g_spu_trampoline_fn = spu_indirect_branch; return;)")
CALL = re.compile(r"(?<!int_enable = [01]; )(ctx->pc = _tg; ctx->host_depth\+\+;) spu_indirect_branch\(ctx\);")
LINK = re.compile(r"\bspu_link\((0x[0-9A-Fa-f]+|\d+)\)")


def indirect(lines, functions):
    """bi and bisl whose target turns out to be a function of this very module (switch
    tables, function pointers) go there directly, under SPU_DIRECT's conditions, and not
    through the dispatcher's search. The running code proves the module resident, as it does for
    SPU_DIRECT. A bi to an address some call of the module returns to may BE that return: it keeps the
    dispatcher, which knows the pending ones. Returns the table the macros look in."""
    # A task's module may have an overlay loaded over part of it, and its lift "functions" there that
    # are data: only the job modules, the job manager and Havok's tasks (single programs, no overlays: CLOSED), and
    # nothing far away from the rest.
    at = sorted(pc for pc, f in functions.items() if pc and pc & 3 == 0 and f.startswith(("jobmod_", "pm_wwsjob_", "havok_")))
    for k in range(1, len(at)):
        if at[k] - at[k - 1] > 0x4000:
            at = at[:k]
            break
    if not at:
        return []
    hit = False
    for i, line in enumerate(lines):
        if "spu_indirect_branch" in line and "ctx->int_enable" not in line:
            new = CALL.sub(r"\1 SPU_RC_CALL(ctx);", JUMP.sub(r"\1 SPU_RC_JUMP(ctx); \2", line))
            hit |= new != line
            lines[i] = new
    if not hit:
        return []
    links = {int(m[1], 0) & 0x3FFFF for l in lines for m in LINK.finditer(l)}
    lo, n = at[0], (at[-1] - at[0]) // 4 + 1
    out = [f"/* functions of this module by address; 0x8000: a call returns there */",
           f"static void (*const rc_fn[])(spu_context*) = {{ 0,"]
    out += ["    " + " ".join(f"{functions[pc]}," for pc in at[i:i + 4]) for i in range(0, len(at), 4)]
    out += ["};", f"static const uint16_t rc_at[{n}] = {{"]
    cell = [f"[{(pc - lo) // 4}] = {k + 1 | (0x8000 if pc in links else 0)}," for k, pc in enumerate(at)]
    out += ["    " + " ".join(cell[i:i + 8]) for i in range(0, len(cell), 8)]
    out += ["};", f"#define SPU_RC_LO 0x{lo:X}u", f"#define SPU_RC_N {n}u"]
    return out


def shape(body):
    text = "\n".join(l.strip() for l in body if "SPU_DIRECT" not in l and l.strip())
    text = re.sub(r"spu_shufb_insd?\(", "spu_shufb(", text)       # spu_lanes.controls()
    text = re.sub(r"spu_shufb_c\((ctx->gpr\[\d+\], ctx->gpr\[\d+\]), [^()]*, (\d+)\)", r"spu_shufb(\1, ctx->gpr[\2])", text)
    text = re.sub(r"spu_perm_c\((ctx->gpr\[\d+\]), [^()]*, (\d+), (\d+), ([01])\)",
                  lambda m: "spu_shufb(%s, %s, ctx->gpr[%s])" % ((m[1], f"ctx->gpr[{m[3]}]", m[2]) if m[4] == "0" else (f"ctx->gpr[{m[3]}]", m[1], m[2])), text)
    return hashlib.sha256(re.sub(r"loc_\w+", "loc", text).encode()).hexdigest()[:16]


def split(text):
    """Statements and braces of one line: ('{', s) opens with prefix s, ('}', ''), (';', s)."""
    out, cur, depth, i, q = [], "", 0, 0, False
    while i < len(text):
        c = text[i]
        if q:
            cur += c
            if c == "\\":
                i += 1
                cur += text[i]
            elif c == '"':
                q = False
        elif text.startswith("/*", i):
            j = text.index("*/", i) + 2
            i = j
            continue
        elif c == '"':
            q = True
            cur += c
        elif c in "([":
            depth += 1
            cur += c
        elif c in ")]":
            depth -= 1
            cur += c
        elif depth == 0 and c == "{":
            out.append(("{", cur.strip()))
            cur = ""
        elif depth == 0 and c == "}":
            if cur.strip():
                raise ValueError(f"unterminated statement: {text}")
            out.append(("}", ""))
        elif depth == 0 and c == ";":
            out.append((";", cur.strip()))
            cur = ""
        else:
            cur += c
        i += 1
    if cur.strip() or depth or q:
        raise ValueError(f"unparsed line: {text}")
    return out


DIRECT = re.compile(r"\bSPU_DIRECT\(ctx, (0x[0-9A-Fa-f]+), (\w+)\)")
LOOP_LINES = 6000        # of merged code one ring may add, over all its entries


def rings(functions):
    """Groups of functions that can reach each other through tail calls."""
    edges = {f: [m[2] for l in body for m in DIRECT.finditer(l) if m[2] in functions] for f, body in functions.items()}
    index, low, on, stack, out = {}, {}, set(), [], []
    for root in functions:
        if root in index:
            continue
        index[root] = low[root] = len(index)
        stack.append(root)
        on.add(root)
        work = [(root, iter(edges[root]))]
        while work:
            v, it = work[-1]
            for w in it:
                if w not in index:
                    index[w] = low[w] = len(index)
                    stack.append(w)
                    on.add(w)
                    work.append((w, iter(edges[w])))
                    break
                if w in on:
                    low[v] = min(low[v], index[w])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[v])
                if low[v] == index[v]:
                    ring = []
                    while not ring or ring[-1] != v:
                        ring.append(stack.pop())
                        on.discard(ring[-1])
                    if len(ring) > 1 or v in edges[v]:
                        out.append(ring)
    return out, edges


def merge(functions):
    """{function: body with its ring inside}, for the functions a ring is entered through."""
    found, edges = rings(functions)
    called = {n for body in functions.values() for l in body for n in re.findall(r"\b(\w+_spu_func_\w+)\(ctx\)", l)}
    users = {}
    for f, to in edges.items():
        for t in to:
            users.setdefault(t, set()).add(f)
    out = {}
    for ring in found:
        ring.sort()
        inside = set(ring)
        if any(shape(functions[f]) in FAST for f in ring):
            continue
        heads = [f for f in ring if f in called or users.get(f, set()) - inside] or ring[:1]
        size = sum(len(functions[f]) for f in ring)
        for head in heads[:max(1, LOOP_LINES // max(size, 1))]:
            out[head] = joined(functions, head, ring)
    return out


def joined(functions, head, members):
    """One body with those of all members, head first; a transfer among them is a goto."""
    body, inside = [], set(members)
    for f in [head] + [f for f in members if f != head]:
        tag = f.rsplit("_", 1)[1]
        body += [f"in_{tag}:", "{"]
        fast = FAST_AT.get(shape(functions[f]))
        if fast and (not fast[2] or any(g.endswith(fast[2]) for g in members)):
            body.append(f"FAST_AT {shape(functions[f])}")
        for l in functions[f]:
            l = re.sub(r"\bloc_(\w+)", rf"loc_{tag}_\1", l)
            body.append(DIRECT.sub(lambda m: f"SPU_NEXT(ctx, {m[1]}, in_{m[2].rsplit('_', 1)[1]}); {m[0]}"
                                   if m[2] in inside else m[0], l))
        body += ["return;", "}"]
    return body


REGION_LINES = int(os.environ.get("SPU_RC_REGION", "0"))      # of one merged function; 0: rings only


def regions(functions, entries, others):
    """{function: body with all that is reached through it alone}, for the entries, functions that are called, and for
    what is reached from several of these. A lifted block has some fifteen instructions, and every transfer between
    two functions stores what the one has changed and loads it in the other; within one there is nothing to do. The
    blocks keep their own functions, for an interrupt's return and the like, and `others`, where a jump through a
    register may go, also with all that is reached through them."""
    _, edges = rings(functions)
    apart = {f for f, body in functions.items() if shape(body) in FAST}
    heads = {f for f in functions if f in entries or f in apart}
    users = {}
    for f, to in edges.items():
        for t in to:
            users.setdefault(t, set()).add(f)
    heads |= {f for f in functions if not users.get(f)}
    size = {f: len(body) + 3 for f, body in functions.items()}
    while True:
        # Dominators: the walk over a graph whose root goes to all heads (Cooper, Harvey, Kennedy).
        order, seen = [], set()
        for h in sorted(heads):
            if h in seen:
                continue
            seen.add(h)
            work = [(h, iter(edges[h] if h not in apart else ()))]
            while work:
                v, it = work[-1]
                w = next((w for w in it if w not in seen), None)
                if w is None:
                    order.append(v)
                    work.pop()
                else:
                    seen.add(w)
                    work.append((w, iter(edges[w] if w not in apart else ())))
        lost = [f for f in functions if f not in seen]
        if lost:                                         # a ring nobody enters
            heads.add(min(lost))
            continue
        number = {f: k for k, f in enumerate(order)}
        root = len(order)
        idom = {f: root for f in heads}
        grew = True
        while grew:
            grew = False
            for f in reversed(order):
                if f in heads:
                    continue
                new = None
                for u in users[f]:
                    if u in apart:
                        new = root
                        break
                    if u not in idom:
                        continue
                    a = number[u]
                    if new is None:
                        new = a
                    while a != new:
                        while a < new:
                            a = idom[order[a]]
                        while new < a:
                            new = idom[order[new]] if new != root else root
                if new is not None and idom.get(f) != new:
                    idom[f] = new
                    grew = True
        kids = {}
        for f in functions:
            if f not in heads and idom[f] == root:       # shared by several
                heads.add(f)
                grew = True
            elif f not in heads:
                kids.setdefault(order[idom[f]], []).append(f)
        if grew:
            continue
        # Too large: the largest part that fits goes off on its own.
        whole, cut = {}, set()
        def weigh(h):
            todo, seq = [h], []
            while todo:
                f = todo.pop()
                seq.append(f)
                todo += kids.get(f, [])
            for f in reversed(seq):
                whole[f] = size[f] + sum(whole[k] for k in kids.get(f, []))
            return seq
        parts = {}
        for h in heads:
            parts[h] = weigh(h)
            if whole[h] > REGION_LINES and len(parts[h]) > 1:
                rest = [f for f in parts[h][1:] if whole[f] <= REGION_LINES] or parts[h][1:]
                cut.add(max(rest, key=lambda f: (whole[f], f)))
        if not cut:
            break
        heads |= cut
    parts.update({f: weigh(f) for f in others if f not in parts and kids.get(f)})
    return {h: joined(functions, h, sorted(part)) for h, part in parts.items() if len(part) > 1 and h not in apart}


def entered(functions, words, alive):
    """(functions that are called, functions a jump through a register may go to)"""
    called = {n for body in functions.values() for l in body for n in re.findall(r"\b(\w+_spu_func_\w+)\(ctx\)", l)}
    out = set()
    for ts in alive[3].values():
        out |= set(ts)
    if words:
        at = {int(f.rsplit("_", 1)[1], 16): f for f in functions}
        out |= {at[w] for w in words.values() if w in at}
        for body in functions.values():                  # but not where the jump to it has been made a plain transfer
            straight = {m[2] for l in body for m in DIRECT.finditer(l)}
            out |= {at[int(x, 0) & 0x3FFFF] for l in body for x in re.findall(r"spu_ila\((0x[0-9A-Fa-f]+|\d+)\)", l)
                    if int(x, 0) & 0x3FFFF in at} - straight
    return called & set(functions), out - called


WORD0 = re.compile(r"ctx->gpr\[(\d+)\]\._u32\[0\](?! *=[^=])")
MAKES = re.compile(r"ctx->gpr\[(\d+)\] = spu_c[bhwd][dx]\(")
COPIES = re.compile(r"ctx->gpr\[(\d+)\] = spu_(?:ori|shlqbyi|ai)\(ctx->gpr\[(\d+)\], 0\)$")
SHUFB = re.compile(r"spu_shufb\((ctx->gpr\[\d+\], ctx->gpr\[\d+\], ctx->gpr\[(\d+)\])\)")


def inserts(items):
    """The shuffles whose control is, on every way there, one made by cbd/chd/cwd/cdd: how an SPU stores
    anything smaller than sixteen bytes. They become spu_shufb_ins, half the work of a general shufb.
    Works on function()'s items, with its notion of what falls through and what a call leaves alone."""
    every = frozenset(range(128))
    at = {}                          # label -> registers that hold such a control on every way seen there

    def walk(final):
        known, stack, gone, out, less = set(), [], False, [], False

        def goes(label):
            nonlocal less
            new = at.get(label, every) & known
            if new != at.get(label, every):
                less = True
            at[label] = frozenset(new)

        for kind, s in items:
            if kind == "label":
                if not gone:
                    goes(s)
                known, gone = set(at.get(s, every)), False
            elif kind == "fast":
                known -= set(s[1])
                if s[2]:
                    goes(f"in_{s[2]}")
            elif kind == "{":
                stack.append((bool(s), set(known), gone))
            elif kind == "}":
                cond, before, was = stack.pop() if stack else (False, known, gone)
                if cond:
                    known, gone = (before if gone else known & before), was
            elif s:
                if final:
                    s = SHUFB.sub(lambda m: f"spu_shufb_ins({m[1]})" if int(m[2]) in known else m[0], s)
                n = re.match(r"SPU_NEXT\(ctx, \w+, (\w+)\)$", s)
                if n:
                    goes(n[1])
                for label in re.findall(r"\bgoto (\w+)", s):
                    goes(label)
                make, copy = MAKES.match(s), COPIES.match(s)
                held = copy and int(copy[2]) in known
                for w in re.findall(r"ctx->gpr\[(\d+)\] = ", s):
                    known.discard(int(w))
                if make:
                    known.add(int(make[1]))
                elif held:
                    known.add(int(copy[1]))
                calls = [] if n or s.startswith("extern ") else [c for c in PASSES.findall(s) if c not in LS]
                if any(c not in KEEPS for c in calls):
                    known = set()
                if re.match(r"return\b|goto ", s) or any(c in ("SPU_DIRECT", "SPU_RET", "SPU_RET_REG") for c in calls):
                    gone = True
            out.append((kind, s))
        return less, out

    if not any(kind == ";" and SHUFB.search(s) for kind, s in items):
        return items
    while walk(False)[0]:
        pass
    return walk(True)[1]


# Modules made by the compiler, whose functions keep to the ABI. The kernels of SPURS and its policies save and
# swap whole register files; edgezlib works at loading only. They store everything as before.
LIVE = re.compile(r"(?:jobmod_|picjob_|havok_|dsp_|mstream_dsp_|msngSPURS_MP3|lsovl_mp3dec)")


# ---- which registers somebody will still read --------------------------------------------------------------
# The lift cuts code into thousands of small functions, and each used to store every register it had written before
# it went on to the next, most of them scratch that nobody reads again: five stores for each load in MotorStorm's
# drawing job, and the compiler had to work out and keep each of those values. So: for every function of the module
# the registers read, on some way from its start, before they are written (`starts`); a store ahead of a transfer
# is left out when the register is not among them. What is not known counts as reading: a function of another module
# reads all of them. A return reads what the ABI hands back or keeps ($0-$11, $80-$127) and whatever is read after
# the calls that may have led there, so a local convention of the module's own is seen as well. A call through a
# pointer reads what the ABI hands over or keeps ($0-$34, $80-$127); so does a jump through one, and besides
# whatever is read from any function on whose address stands as a word in the image, a switch table's say. With no
# image at hand such a jump reads everything. A stop is a call too, but the trap of a failed check (stopd, 0x3FFF,
# and the zeros between functions) is the end of it all: the console's SPU never comes back from one.
#   SPU_RC_NOLIVE=1  store them all, as before (the strict test of whole register files needs that)
#   SPU_RC_CHECK=1   instead of a register that is not stored write rubbish, and report whoever loads it after all
LOADED = spu_lanes.LOAD
# Whole programs that nobody calls into but at their start. Not those of which a part is moved elsewhere (picjob_).
CLOSED = lambda name: bool(re.match(r"jobmod_|havok_", name)) and not HOME.joinpath(name.replace("jobmod_", "picjob_").rsplit("_", 1)[0] + "_08000").exists()
HOME = Path(".")             # the directory of the modules
ALL = (1 << 128) - 1
KEPT = sum(1 << n for n in [*range(12), *range(80, 128)])
HANDED = sum(1 << n for n in [*range(35), *range(80, 128)])
ANY_CALL = re.compile(r"^(\w+)\(ctx\)$")
QUIET = ("spu_wrch", "spu_rdch", "spu_rchcnt", "spu_drain_call", "spu_img_restore", "spu_unsupported", "spu_arch_fence", "spu_halt")


def bits(regs):
    return sum(1 << n for n in set(regs))


def job_image(src):
    """{address: word} of all that a job's module is loaded with. image() has its code alone, as registered; the constants
    are behind it, in the engine's ELF."""
    name, home = src.parent.name, src.parent.parent
    f, elf = home / "jobmods_register.c", home.parent.parent / "elf" / "EBOOT.elf"
    if not name.startswith("jobmod_") or not f.exists() or not elf.exists():
        return {}
    m = re.search(re.escape(name) + r"_spu_recomp_register\(\);[^\n]*\n\s*if \(!spu_overlay_register_verified_region\((0x\w+?)u, 0x4000u,", f.read_text())
    if not m:
        return {}
    ea, raw = int(m[1], 0), elf.read_bytes()
    head, size, count = int.from_bytes(raw[0x20:0x28], "big"), int.from_bytes(raw[0x36:0x38], "big"), int.from_bytes(raw[0x38:0x3A], "big")
    for k in range(count):
        p = raw[head + k * size:][:size]
        kind, at, va, n = int.from_bytes(p[:4], "big"), *(int.from_bytes(p[i:i + 8], "big") for i in (8, 16, 32))
        if kind == 1 and va <= ea < va + n:
            b = raw[at + ea - va:at + n]
            if b[0x20:0x24] == b"\xc0\xde\xc0\xde":
                n = int.from_bytes(b[0x14:0x18], "big") - 32          # the rest is empty
                return {0x4000 + i: int.from_bytes(b[i:i + 4], "big") for i in range(0x30, n - 3, 4)}
    return {}


def image(src):
    """{address: word} of the module's bytes, from the file that registers it or its ELF, or None."""
    name, home = src.parent.name, src.parent.parent
    for f in sorted(home.glob("*_register.c")):
        t = f.read_text()
        if f"{name}_spu_recomp_register();" not in t:
            continue
        a = re.search(r"\{\s*(0x\w+?)u?, *(?:sizeof )?\w+, *(\w+) *\};\s*spu_begin_image\(\d+\); *" + name + "_spu_recomp_register", t) \
            or re.search(r"\((0x\w+?)u?, *sizeof (code_" + name + r")\b", t) or re.search(r"\{\s*(0x\w+?)u?, *\w+, *(" + name + r"_seg0)\b", t)
        b = a and re.search(r"\b" + a[2] + r"\[[^\]]*\] = \{([^}]*)\}", t)
        if b:
            raw = bytes(int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+|\d+", b[1]))
            at = int(a[1], 0)
            return {at + i: int.from_bytes(raw[i:i + 4], "big") for i in range(0, len(raw) - 3, 4)}
    for f in home.parent.parent.glob(f"spu_programs/*/{name}.elf"):
        raw, out = f.read_bytes(), {}
        head, size, count = int.from_bytes(raw[28:32], "big"), int.from_bytes(raw[42:44], "big"), int.from_bytes(raw[44:46], "big")
        for k in range(count):
            kind, at, va, _, n = (int.from_bytes(raw[head + k * size + 4 * i:][:4], "big") for i in range(5))
            if kind == 1:
                out |= {va + i: int.from_bytes(raw[at + i:at + i + 4], "big") for i in range(0, n - 3, 4)}
        return out
    return None


def passes(s, registers=False):
    """Whether a statement lets something else change the local store or, with `registers`, the registers."""
    calls = [] if s.startswith(("extern ", "SPU_NEXT(")) else [c for c in PASSES.findall(s) if c not in LS and c != "SPU_RC_JUMP"]
    return any(c not in KEEPS for c in calls) if registers else bool(calls) and not LATCH.search(s)


class flow:
    """The items of one function as a graph, and the registers alive before each of them."""

    def __init__(self, items):
        n = len(items)
        self.items, self.passes = items, passes
        self.uses, self.kills, self.next, self.goes, self.calls, self.back = [0] * n, [0] * n, [()] * n, [None] * n, [None] * n, [False] * n
        self.jumps, self.jumped, self.inside, block = [False] * n, None, [None] * n, None
        where = {s: k for k, (kind, s) in enumerate(items) if kind == "label"}
        opened, match, code = [], {}, None
        for k, (kind, s) in enumerate(items):
            if kind == "{":
                opened.append(k)
            elif kind == "}":
                match[opened.pop()] = k
        close = {b: a for a, b in match.items()}
        saved = [(a, b) for a, b in match.items() if items[a][1] == "if (ctx->irq_saved)"]
        for k, (kind, s) in enumerate(items):
            to = [k + 1]
            block = s[3:] if kind == "label" and s.startswith("in_") else block
            self.inside[k] = block
            if kind == "fast":
                self.uses[k] = bits(int(x) for x in re.findall(r"\bg(\d+)\b", s[0]))
                if s[2]:
                    to.append(where[f"in_{s[2]}"])
            elif kind == "{":
                self.uses[k] = bits(int(x) for x in GPR.findall(s))
                if s:
                    to.append(match[k] + 1)
            elif kind == "}":
                a = close[k]
                if items[a][1] and not items[a][1].startswith(("if ", "if(", "else")):
                    to.append(a)                         # a loop of the host's
                if k + 1 < n and items[k + 1][0] == "{" and items[k + 1][1].startswith("else"):
                    to.append(match[k + 1] + 1)
            elif kind == ";" and s:
                m = re.match(r"ctx->gpr\[(\d+)\] = ", s)
                self.uses[k] = bits(int(x) for x in GPR.findall(s[m.end():] if m else s))
                if m:
                    self.kills[k] = 1 << int(m[1])
                labels = [t for t in re.findall(r"\bgoto (\w+)|SPU_NEXT\(ctx, \w+, (\w+)\)", s) for t in t if t]
                to += [where[t] for t in labels]
                if s.startswith("goto "):
                    to = to[1:]
                d = DIRECT.search(s)
                call = ANY_CALL.match(s)
                if d:
                    self.goes[k], to = d[2], []
                elif s.startswith(("SPU_RET(", "SPU_RET_REG(")):
                    self.back[k], to = True, []
                    r = re.match(r"SPU_RET_REG\(ctx, (\w+)\)", s)
                    if r:
                        self.uses[k] |= 1 << int(r[1], 0)
                elif s.startswith("return") or "g_spu_trampoline_fn" in s or s.startswith("SPU_RC_JUMP"):
                    # The end of an interrupt (static_switches): its target is the SPU_DIRECT after the block.
                    end = next((b for a, b in saved if a < k < b), None)
                    if end is not None:
                        to = [end + 1]
                    elif "g_spu_trampoline_fn = spu_indirect_branch" in (s, items[k - 1][1]):    # and its return
                        self.jumps[k], to = True, []
                    elif s == "return":
                        self.back[k], to = True, []
                    elif not s.startswith("SPU_RC_JUMP"):
                        self.uses[k], to = ALL, []
                elif s.startswith("ctx->stop_code = "):
                    code = int(s[17:].rstrip("u"), 0)
                elif s == "spu_mp3_ring(ctx)":           # a hand-made patch (tools/patch_mp3_ring.py)
                    self.uses[k] = bits((13, 15, 90, 93))
                elif s == "spu_stop(ctx)":
                    self.uses[k] = 0 if code in (0, 0x3FFF) else HANDED
                elif call and "_spu_func_" in call[1]:
                    self.calls[k] = call[1]
                elif not s.startswith("extern ") and not s.startswith("SPU_NEXT("):
                    if any(c not in QUIET and c not in LS for c in PASSES.findall(s)):
                        far = s in ("SPU_RC_CALL(ctx)", "spu_indirect_branch(ctx)")
                        self.uses[k] = HANDED if far else ALL
                        if far:
                            self.calls[k] = ""
            self.next[k] = [t for t in to if t < n]
            if any(t >= n for t in to):
                self.uses[k] = ALL                       # off the end: not something the lift writes
        self.before = [0] * n

    def solve(self, starts, back, anywhere, tables, name):
        """True if what is alive at the start has grown. back: what is read after a return from here."""
        if self.jumped is None:                          # by function: a merged ring has the blocks of several
            self.jumped = {k: tables.get(self.inside[k] or name) for k, j in enumerate(self.jumps) if j}
        b, first = self.before, self.before[0] if self.before else 0
        again = True
        while again:
            again = False
            for k in range(len(b) - 1, -1, -1):
                live = 0
                for t in self.next[k]:
                    live |= b[t]
                live = live & ~self.kills[k] | self.uses[k]
                if self.goes[k]:
                    live |= starts.get(self.goes[k], ALL)
                elif self.calls[k]:
                    live |= starts.get(self.calls[k], ALL)
                elif self.back[k]:
                    live |= back
                elif self.jumps[k]:
                    if self.jumped[k]:
                        for t in self.jumped[k]:
                            live |= starts[t]
                    else:
                        live |= anywhere | back
                if live & ~b[k]:
                    b[k] |= live
                    again = True
        return bool(b) and b[0] != first

    def after(self):
        """(function called, or "" for one through a pointer, registers alive after it) for each call."""
        for k, c in enumerate(self.calls):
            if c is not None:
                live = 0
                for t in self.next[k]:
                    live |= self.before[t]
                yield c, live


def itemize(body):
    out = []
    for line in body:
        m = LABEL.match(line)
        if m:
            out.append(("label", m[1]))
        elif line.startswith("FAST_AT "):
            out.append(("fast", FAST_AT[line.split()[1]]))
        elif line.strip():
            out += split(line)
    return out


def switches(functions, words):
    """{function: the functions its jump through a register goes on to}, for the switches: a jump to a word of a table
    of addresses, or of distances from the table's own start, when the table's address is a constant set in this
    function or in whatever goes on to it. No entry for a jump that is anything else."""
    at = {int(f.rsplit("_", 1)[1], 16): f for f in functions}
    parsed = {f: itemize(body) for f, body in functions.items()}
    users = {}
    for f, body in functions.items():
        for l in body:
            for m in DIRECT.finditer(l):
                users.setdefault(m[2], set()).add(f)
    # Entered in other ways too: by a call, or by whoever has the address.
    straight = {(f, m[2]) for f, body in functions.items() for l in body for m in DIRECT.finditer(l)}
    returned = set()
    entered = {m[1] for items in parsed.values() for kind, s in items if kind == ";" for m in [ANY_CALL.match(s)] if m}
    imaged = {at[w] for w in words.values() if w in at} if words else set(functions)
    for f, body in functions.items():
        for l in body:
            for x in re.findall(r"\bspu_ila\((0x[0-9A-Fa-f]+|\d+)\)|\bspu_drain_call\(ctx, (0x[0-9A-Fa-f]+|\d+)", l):
                t = at.get(int(x[0] or x[1], 0) & 0x3FFFF)
                if t and (x[1] or (f, t) not in straight):
                    (returned if x[1] else entered).add(t)
    begun = set(entered)                 # and those a call only comes back to, with the kept registers as they were
    entered |= returned | imaged

    def made(f, r, end=None):
        """The last value given to a register in f before item `end`."""
        for k in range((len(parsed[f]) if end is None else end) - 1, -1, -1):
            m = re.match(r"ctx->gpr\[(\d+)\] = (.*)$", parsed[f][k][1]) if parsed[f][k][0] == ";" else None
            if m and int(m[1]) == r:
                return k, m[2]
        return None

    def constants(f, r, end=None, depth=5, seen=None, cases=None):
        """All values a register can have as constants, or None. seen: the functions being asked for a kept register;
        cases: gets those on the way that the image has the address of. It holds if that is only in the table this finds."""
        d = made(f, r, end)
        if d:
            m = re.match(r"spu_ila\((0x[0-9A-Fa-f]+|\d+)\)$", d[1])
            if m:
                return {int(m[1], 0) & 0x3FFFF}
            m = re.match(r"spu_link\((0x[0-9A-Fa-f]+|\d+)\)$", d[1])
            if m:
                return {int(m[1], 0) & 0x3FFFF}
            m = re.match(r"spu_(?:ori|shlqbyi|ai)\(ctx->gpr\[(\d+)\], (-?\d+)\)$", d[1])
            if not m or m[2] != "0" and "_ai(" not in d[1]:
                return None
            c = constants(f, int(m[1]), d[0], depth, seen, cases)
            return c and {x + int(m[2]) & 0x3FFFF for x in c}
        if r > 79:                       # across calls and around loops too: that is what these are for
            seen, out = seen or {(f, r)}, set()
            if f in begun or len(seen) > 400 or (cases is None if f in imaged else not users.get(f)):
                return None
            if f in imaged:
                cases.add(f)
            for u in users.get(f, ()):
                if (u, r) not in seen:
                    seen.add((u, r))
                    c = constants(u, r, None, depth, seen, cases)
                    if c is None:
                        return None
                    out |= c
            return out
        # From before: not across a call, which may have changed it.
        if not depth or not users.get(f) or f in entered:
            return None
        out = set()
        for u in users[f]:
            c = constants(u, r, None, depth - 1)
            if c is None:
                return None
            out |= c
        return out

    def word(f, r, end):
        """(item, addresses' registers, function) if the register is a word loaded from a sum of two."""
        for _ in range(4):
            d = made(f, r, end)
            if not d and len(users.get(f, ())) == 1 and f not in entered:      # in the block before
                f, end = next(iter(users[f])), None
                d = made(f, r, end)
            if not d:
                return None
            m = re.match(r"spu_ls_read128\(ctx, ctx->gpr\[(\d+)\]\._u32\[0\] \+ ctx->gpr\[(\d+)\]\._u32\[0\]\)$", d[1])
            if m:
                return d[0], (int(m[1]), int(m[2])), f
            m = re.match(r"spu_(?:rotqby|ori|shlqbyi)\(ctx->gpr\[(\d+)\], ", d[1])
            if not m:
                return None
            r, end = int(m[1]), d[0]
        return None

    out, tabled, holes, bases, straight_on = {}, {}, set(), set(), {}
    mentions = collections.Counter(words.values() if words else ())
    for f, items in parsed.items():
        sites = [k for k, (kind, s) in enumerate(items) if s == "g_spu_trampoline_fn = spu_indirect_branch"]
        if len(sites) != 1 or not words:
            continue
        m = next((m for k in range(sites[0] - 1, -1, -1) for m in [re.match(r"ctx->pc = ctx->gpr\[(\d+)\]\._u32\[0\]$", str(items[k][1]))] if m), None)
        if not m:
            continue
        r, base, cases = int(m[1]), None, set()
        to = constants(f, r, sites[0])                   # brsl $2, .+4; ai $2, $2, 8; bid $2: interrupts off
        if to and all(t in at for t in to):
            out[f] = {at[t] for t in to}
            if len(to) == 1 and not any("ctx->irq_saved" in l for l in functions[f]):      # static_switches() was here
                straight_on[f] = min(to), int(m[1])
            continue
        d = made(f, r, sites[0])
        add = d and re.match(r"spu_a\(ctx->gpr\[(\d+)\], ctx->gpr\[(\d+)\]\)$", d[1])
        if add:                                          # a distance and the table's start
            for x, y in ((int(add[1]), int(add[2])), (int(add[2]), int(add[1]))):
                w, c = word(f, x, d[0]), constants(f, y, d[0], cases=cases)
                if w and c:
                    base = c if any(constants(w[2], z, w[0], cases=cases) == c for z in w[1]) else None
                    far = True
        else:
            w = word(f, r, sites[0])
            if w:
                got = [c for c in (constants(w[2], z, w[0], cases=cases) for z in w[1]) if c]
                base, far = got[0] if len(got) == 1 else None, False
        if not base:
            continue
        bound = [int(b[1]) + 1 for kind, s in items + (parsed[w[2]] if w[2] != f else []) if kind == ";" for b in [re.match(r"ctx->gpr\[\d+\] = spu_clgti\(ctx->gpr\[\d+\], (\d+)\)$", s)] if b]
        found, mine = set(), []
        for c in base:
            n, missed, gap = 0, 0, False
            while c + 4 * n in words and n < 1024 and (missed < 3 or n < max(bound, default=0)):
                t = at.get((c if far else 0) + words[c + 4 * n] & 0x3FFFF) if words[c + 4 * n] else None
                missed = 0 if t else missed + 1
                if t:
                    found.add(t)
                    if not far:
                        mine.append((t, c + 4 * n))
                    if gap:
                        holes.add(f)
                elif n < max(bound, default=0):
                    holes.add(f)
                gap |= not t
                n += 1
        if any(len([1 for x in mine if x[0] == t]) != mentions[int(t.rsplit("_", 1)[1], 16)] for t in cases):
            continue                                     # the image has a case's address elsewhere too
        for t, x in mine:
            tabled.setdefault(t, set()).add(x)
        if found:
            out[f] = found
            bases |= base
    return out, tabled, holes, bases, straight_on


def targets(functions, words, reached):
    """The functions any other jump through a register may go on to. With no image: any."""
    if not words:
        return set(functions)
    at = {int(f.rsplit("_", 1)[1], 16): f for f in functions}
    return {at[w] for w in words.values() if w in at} | set(functions) - reached     # and those nobody goes to in so many words


def liveness(functions, words):
    """({function: registers alive at its start}, {function: registers alive after a return from it},
    registers alive at a jump through a register that is no switch, {function: where its switch goes})."""
    graphs = {f: flow(itemize(body)) for f, body in functions.items()}
    users = {}
    for f, g in graphs.items():
        for t in {t for t in g.goes + g.calls if t}:
            users.setdefault(t, set()).add(f)
    reached = {t for g in graphs.values() for t in g.calls + g.goes if t}
    tables = switches(functions, words)[0]
    listed = targets(functions, words, reached | {t for ts in tables.values() for t in ts})
    for f, ts in tables.items():
        for t in ts:
            users.setdefault(t, set()).add(f)
    starts, back = {f: 0 for f in functions}, {f: KEPT for f in functions}
    anywhere, far = HANDED if words else ALL, 0          # far: alive after a call through a pointer
    todo, waiting = list(functions), set(functions)

    def again(fs):
        for u in fs:
            if u not in waiting:
                todo.append(u)
                waiting.add(u)

    def returns(f, live):
        if f in back and live & ~back[f]:
            back[f] |= live
            again((f,))

    while todo:
        f = todo.pop()
        waiting.discard(f)
        g = graphs[f]
        if g.solve(starts, back[f], anywhere, {f: tables[f]} if f in tables else {}, f):
            starts[f] = g.before[0]
            again(users.get(f, ()))
            if f in listed and starts[f] & ~anywhere:
                anywhere |= starts[f]
                again([u for u, h in graphs.items() if any(h.jumps) and u not in tables])
        for t in {t for t in g.goes if t}:               # who goes on there returns to this one's caller
            returns(t, back[f])
        if any(g.jumps):
            for t in tables.get(f, listed):
                returns(t, back[f])
        for c, live in g.after():
            if c:
                returns(c, live)
            elif live & ~far:
                far |= live
                for t in functions:
                    if t in listed or t not in reached:
                        returns(t, far)
    return starts, back, anywhere, tables


def function(body, name, alive=None):
    alone = FAST_AT.get(shape(body))
    if alone and not alone[2]:
        body = [f"FAST_AT {shape(body)}"] + body
    used = {int(n) for line in body for n in GPR.findall(line)}
    for line in body:
        if line.startswith("FAST_AT "):
            used |= {int(n) for n in re.findall(r"\bg(\d+)\b", FAST_AT[line.split()[1]][0])}
    used = sorted(used)
    if len(used) == 0 and not any("spu_ls_" in l for l in body):
        return ["        " + FAST_AT[l.split()[1]][0] if l.startswith("FAST_AT ") else l for l in body]
    written = set()
    items = []
    labels = False
    for line in body:
        m = LABEL.match(line)
        if m:
            items.append(("label", m[1]))
            labels = True
            continue
        if not line.strip():
            continue
        if line.startswith("FAST_AT "):
            fast = FAST_AT[line.split()[1]]
            items.append(("fast", fast))
            written |= set(fast[1])
            continue
        for kind, s in split(line):
            items.append((kind, s))
            for part in re.finditer(r"ctx->gpr\[(\d+)\](\S*) = ", s):
                if part[2]:
                    raise ValueError(f"{name}: partial register write: {s}")
                written.add(int(part[1]))
            if re.search(r"ctx->gpr\[\d+\][^ ]* (?:[-+*/|&^]|<<|>>)?=(?!=) ?", re.sub(r"ctx->gpr\[\d+\] = ", "", s)):
                raise ValueError(f"{name}: unexpected register write: {s}")
            if re.search(r"&ctx->gpr|ctx->gpr(?!\[\d+\])", s):
                raise ValueError(f"{name}: register file escapes: {s}")

    if not os.environ.get("SPU_RC_NOINS"):
        items = inserts(items)
    lives = None
    if alive:                            # the registers alive before each item, as sets
        g = flow(items)
        starts, back, anywhere, tables = alive
        # A ring's members return to the callers of any of them.
        inside = {f"in_{f.rsplit('_', 1)[1]}": f for f in back} if any(k == "label" and s.startswith("in_") for k, s in items) else {}
        own = [inside[s] for k, s in items if k == "label" and s in inside] or [re.search(r"void (\w+)", name)[1]]
        late = 0
        for f in own:
            late |= back[f]
        g.solve(starts, late, anywhere, {k: v for f, v in tables.items() for k in (f, f.rsplit("_", 1)[1])}, own[0])
        lives = [{n for n in used if b >> n & 1} for b in g.before] + [set(used)]
    check = bool(os.environ.get("SPU_RC_CHECK"))
    sub = lambda s: GPR.sub(r"g\1", WORD0.sub(r"spu__w0(g\1)", s)).replace("spu_ls_read128(ctx, ", "spu_rc_ls_read(ls_, ") \
                       .replace("spu_ls_write128(ctx, ", "spu_rc_ls_write(ls_, ")
    def loads(regs, look="SPU_RC_FRESH"):
        regs = sorted(regs)
        look = [f"        {look}(ctx, 0x{bits(regs) >> 64:X}ull, 0x{bits(regs) & (1 << 64) - 1:X}ull);"] if check and look and regs else []
        return look + ["        " + " ".join(f"g{n} = ctx->gpr[{n}];" for n in regs[i:i + 8]) for i in range(0, len(regs), 8)]

    head = ["        uint8_t* const ls_ = ctx->ls; (void)ls_;"]
    for i in range(0, len(used), 12):
        head.append("        u128 " + ", ".join(f"g{n}" for n in used[i:i + 12]) + ";")
    # A register is loaded where it is first needed after the entry or after a call, not all of them at once:
    # there are far more than the host has, and the compiler moved most of them on to its stack at once.
    # `held` has the locals that are current. What must be so at a label is what some way there has changed
    # (the context is stale for it), and at the top of a loop also what the loop reads: it is loaded before
    # the jump, once.
    eager = shape(body) in FAST
    if eager:
        head += loads(lives[0] if lives else used) + ["        " + FAST[shape(body)]]
    where = {s: k for k, (kind, s) in enumerate(items) if kind == "label"}
    targets = [(k, t) for k, (kind, s) in enumerate(items) if kind in (";", "{") and s
               for t in re.findall(r"\bgoto (\w+)|SPU_NEXT\(ctx, \w+, (\w+)\)", s) for t in t if t]
    loops = {t for k, t in targets if t in where and where[t] < k}

    def reads(s):
        m = re.match(r"ctx->gpr\[(\d+)\] = ", s)
        return {int(n) for n in GPR.findall(s[m.end():] if m else s)}

    def first_reads(label):
        """What the code from the label on reads before writing it, up to the next call it always makes."""
        out, made, depth, low = set(), set(), 0, None
        for kind, s in items[where[label] + 1:]:
            if kind == "fast":
                out |= {int(n) for n in re.findall(r"\bg(\d+)\b", s[0])} - made
            elif kind == "{":
                out |= reads(s) - made
                depth += 1
            elif kind == "}":
                depth -= 1
            elif kind == ";" and s:
                low = depth if low is None else min(low, depth)
                out |= reads(s) - made
                m = re.match(r"ctx->gpr\[(\d+)\] = ", s)
                if m and depth <= low:
                    made.add(int(m[1]))
                calls = [c for c in PASSES.findall(s) if c not in LS and c not in KEEPS]
                if depth <= low and (calls or re.match(r"return\b|goto ", s)) and not s.startswith("extern "):
                    break
        return out & set(used)

    wanted = {t: first_reads(t) & (lives[where[t]] if lives else set(used)) for t in loops}
    reach = {}                       # label -> registers some way there has written since the last store
    here = {}                        # label -> locals that are current on every way there
    early = {}                       # index of an opening brace -> registers to load before it

    def emit():
        """One pass; True if it learned something that changes an earlier part."""
        out = []
        dirty = set()
        held = set(used) if eager else set()
        stack = []
        returned = False             # nothing falls through to here
        grew = False

        lost, lost_at = set(), []    # with SPU_RC_CHECK: written, and not stored because nobody reads it

        def drop(k):
            """What nobody reads from item k on need not be stored."""
            nonlocal dirty, lost
            if lives:
                lost.update(dirty - lives[k])
                dirty = dirty & lives[k]

        def spill():
            if not dirty <= held:
                raise ValueError(f"{name}: stores a register it does not hold")
            if check and (lost or dirty):
                a, b = bits(lost - dirty), bits(dirty)
                out.append(f"        SPU_RC_STALE(ctx, 0x{a >> 64:X}ull, 0x{a & (1 << 64) - 1:X}ull, 0x{b >> 64:X}ull, 0x{b & (1 << 64) - 1:X}ull);")
            if dirty:
                out.append("        " + " ".join(f"ctx->gpr[{n}] = g{n};" for n in sorted(dirty)))

        def need(regs, look="SPU_RC_FRESH"):
            nonlocal held
            new = regs - held
            if new:
                out.extend(loads(new, look))
                held |= new

        def goes(label):
            nonlocal grew
            to = dirty & lives[where[label]] if lives else dirty
            if not to <= reach.setdefault(label, set()):
                reach[label] |= to
                grew = True
            need(reach[label] | wanted.get(label, set()), look="SPU_RC_MAYBE")     # some of them just in case
            now = here.get(label, set(used)) & held
            if now != here.get(label):
                here[label] = now
                grew = True

        for k, (kind, s) in enumerate(items):
            drop(k)
            if kind == "label" and s.startswith("in_"):
                place[0] = int(s[3:], 16)
            if kind == "{":
                lost_at.append(set(lost))
            elif kind == "}":
                before, plain = lost_at.pop(), not stack[-1][0]
                lost = lost if plain else before | (set() if returned else lost)
            if kind == "label":
                if not returned:
                    goes(s)
                else:
                    lost = set()
                dirty = set(reach.setdefault(s, set()))
                held = here.get(s, set(used)) | dirty | wanted.get(s, set())     # goes() sees to the last two
                returned = False
                out.append(f"{s}:;")
                continue
            if kind == "fast":
                need({int(n) for n in re.findall(r"\bg(\d+)\b", s[0])})
                dirty |= set(s[1])
                if s[2]:
                    goes(f"in_{s[2]}")
                out.append("        " + s[0].replace("NEXT", f"in_{s[2]}"))
                continue
            if kind == "{":
                if PASSES.search(re.sub(r"\bspu_ls_\w+\(ctx", "", s)):
                    raise ValueError(f"{name}: context passed in a condition: {s}")
                if s.startswith("else") and (reads(s) | early.get(k, set())) - held:
                    raise ValueError(f"{name}: a load between if and else: {s}")
                need(reads(s) | early.get(k, set()))
                stack.append((bool(s), set(dirty), set(held), returned, k))
                out.append(f"        {sub(s)} {{")
                continue
            if kind == "}":
                if not stack:
                    raise ValueError(f"{name}: unbalanced braces")
                cond, before, had, was, opened = stack.pop()
                if cond:
                    if lives:
                        before = before & lives[k + 1]
                        dirty = dirty & lives[k + 1]
                    if returned:
                        dirty, held = before, had
                    else:
                        if dirty - had:              # changed in here, still in the context on the way around
                            early.setdefault(opened, set()).update(dirty - had)
                            grew = True
                        dirty |= before
                        if dirty - held:             # changed before, stored and given up in here
                            need(dirty - held)
                        held &= had | dirty
                    returned = was
                out.append("        }")
                continue
            if not s:
                continue
            m = re.match(r"SPU_NEXT\(ctx, \w+, (\w+)\)$", s)
            if m:                    # a goto when nothing is pending, else on to the tail call after it
                goes(m[1])
                out.append(f"        {s.replace('SPU_NEXT', 'SPU_RC_GO' if onward(k, s, m[1]) else 'SPU_RC_LOOK') if alive else s};")
                continue
            calls = [c for c in PASSES.findall(s) if c not in LS]
            if s.startswith("extern "):
                calls = []
            leaves = re.search(r"\breturn\b", s) or any(c in ("SPU_DIRECT", "SPU_RET", "SPU_RET_REG") for c in calls)
            if s.startswith(("if ", "if(", "else", "do ", "while", "for ")):
                if calls or leaves:
                    raise ValueError(f"{name}: unbraced branch leaves: {s}")
            need(reads(s))
            for label in re.findall(r"\bgoto (\w+)", s):
                goes(label)
            latch = calls == ["spu_wrch"] and LATCH.search(s) or alive and len(calls) == 1 and COMMAND.search(s)
            if (calls and not latch) or leaves:
                spill()
                if not leaves:
                    dirty = set()
                    lost.clear()
            m = re.match(r"ctx->gpr\[(\d+)\] = ", s)
            t = DIRECT.search(s)
            if t and alive:
                s = s.replace("SPU_DIRECT(", "SPU_RC_ON(" if onward(k, s, t[2]) else "SPU_RC_BACK(")
            # SPU_RET reads the link register from the context, which is current here.
            out.append(f"        {sub(s)};")
            if calls and not latch and not leaves and any(c not in KEEPS for c in calls):
                held = set()
            if m:
                dirty.add(int(m[1]))
                held.add(int(m[1]))
                lost.discard(int(m[1]))
            elif "ctx->gpr" in re.sub(r"==", "", s) and re.search(r"ctx->gpr\[\d+\] = ", s):
                raise ValueError(f"{name}: buried register write: {s}")
            returned = bool(leaves) or s.startswith("goto ")
        if stack:
            raise ValueError(f"{name}: unbalanced braces")
        if not returned:
            spill()
        return grew, out

    place = [0]                      # address of the block being written

    def onward(k, s, target):
        """Whether a transfer goes forward. SPU_DIRECT and SPU_NEXT look every time whether an interrupt or the driver
        wants the SPU, five loads and as many branches for a block of some fifteen instructions. An interrupt may
        as well come a few blocks later, and every loop has a transfer backwards, which looks. So does one that
        turned the interrupts on, and one that turned them off need not."""
        if not alive or os.environ.get("SPU_RC_NOQUICK"):
            return False
        switched = [t[-1] for _, t in items[max(0, k - 4):k] if t and t.startswith("ctx->int_enable = ")]
        return switched[-1] == "0" if switched else int(target.rsplit("_", 1)[1], 16) > place[0]

    grew = True
    while grew:
        place[0] = int(re.search(r"void \w+_([0-9A-F]{8})\(", name)[1], 16) if alive else 0
        grew, tail = emit()
    return head + tail


def function_by_word(body, name, alive):
    """function() for a module whose registers' readers are known (spu_lanes.analysis): each register has two locals, the
    whole of it (gN) or its first word (wN), whichever its readers from there on need. In the sets below a register's
    number stands for the first, and with 128 added for the second. At a label, at a transfer and in the context it
    is the one that code from there on asks for; in between, whatever it was made as."""
    fixed = FAST_AT.get(shape(body))
    if fixed and not fixed[2]:
        body = [f"FAST_AT {shape(body)}"] + body
    items = itemize(body)
    for kind, s in items:
        if kind == ";" and (re.search(r"ctx->gpr\[\d+\][^ ]* (?:[-+*/|&^]|<<|>>)?=(?!=) ?", re.sub(r"^ctx->gpr\[\d+\] = ", "", s))
                            or re.search(r"&ctx->gpr|ctx->gpr(?!\[\d+\])", s)):
            raise ValueError(f"{name}: unexpected use of a register: {s}")
    if not os.environ.get("SPU_RC_NOINS"):
        items = inserts(items)
    inside = {f"in_{f.rsplit('_', 1)[1]}": f for f in alive.graphs}
    own = [inside[s] for k, s in items if k == "label" and s in inside] or [re.search(r"void (\w+)", name)[1]]
    g, before, after = alive.of(items, own)
    w = g.w
    for k, (kind, s) in enumerate(items):
        if kind == "fast":           # a register that the code itself does not ask for may hold anything
            asks = {int(n) for n in re.findall(r"(?<!&)\bg(\d+)\b", re.sub(r"\bg\d+ = ", "", s[0]))}
            unread = sorted(n for n in asks if not (after[k][0] | after[k][1]) >> n & 1)
            if unread:
                raise ValueError(f"{name}: {s[0][:40]}: nobody fills registers {unread}")
    some = {} if os.environ.get("SPU_RC_NOLANES") else alive.lanes(g, before, own)
    check = bool(os.environ.get("SPU_RC_CHECK"))
    where = {s: k for k, (kind, s) in enumerate(items) if kind == "label"}

    def as_asked(state, n):
        """How a register is kept where `state` is read: 0-127, 128-255, or None if it is not read."""
        return n if state[1] >> n & 1 else n + 128 if state[0] >> n & 1 else None

    def all_asked(state):
        return {n if state[1] >> n & 1 else n + 128 for n in range(128) if state[0] >> n & 1}

    reads_at = {}                    # item -> [(item of the rotation, address, count)] to read there as a word
    for k, (at, addr, count) in w.turned.items():
        if at != k:
            reads_at.setdefault(at, []).append((k, addr, count))
    catch = {}                       # item -> what to keep of it for a store further on
    for k, parts in w.put.items():
        for c, i in parts:
            catch.setdefault(c, set()).add("p")
            catch.setdefault(i, set()).add("y")

    jumps = [(k, t) for k, (kind, s) in enumerate(items) if kind in (";", "{") and s
             for t in re.findall(r"\bgoto (\w+)|SPU_NEXT\(ctx, \w+, (\w+)\)", s) for t in t if t]
    loops = {t for k, t in jumps if t in where and where[t] < k}

    def reads(k):
        """The registers an item reads, going by what is wanted of its result."""
        t = w.sets[k]
        if t is None:
            return w.none[k][0] | w.save[k]
        a = after[k]
        return w.none[k][0] | (w.whole[k][0] if a[1] >> t & 1 else w.word[k][0] if a[0] >> t & 1 else 0)

    def first_reads(label):
        """What the code from the label on reads before writing it, up to the next call it always makes."""
        out, made, depth, low = 0, 0, 0, None
        for k in range(where[label] + 1, len(items)):
            kind, s = items[k]
            if kind in ("fast", "{"):
                out |= reads(k) & ~made
                depth += kind == "{"
            elif kind == "}":
                depth -= 1
            elif kind == ";" and s:
                low = depth if low is None else min(low, depth)
                if reads(k) != spu_lanes.ALL:
                    out |= reads(k) & ~made
                if w.sets[k] is not None and depth <= low:
                    made |= 1 << w.sets[k]
                if depth <= low and (passes(s, True) or re.match(r"return\b|goto ", s)):
                    break
        return {x for x in (as_asked(before[where[label]], n) for n in range(128) if out >> n & 1) if x is not None}

    wanted = {t: first_reads(t) for t in loops}
    reach = {}                       # label -> registers some way there has written since the last store
    here = {}                        # label -> locals that are current on every way there
    early = {}                       # index of an opening brace -> registers to load before it
    eager = shape(body) in FAST
    first_pc = int(re.search(r"void \w+_([0-9A-F]{8})\(", name)[1], 16)
    quick = not os.environ.get("SPU_RC_NOQUICK")

    def emit():
        """One pass; True if it learned something that changes an earlier part."""
        out, stack = [], []
        dirty, held = set(), set()   # written and not stored; current
        lost, lost_at = set(), []    # with SPU_RC_CHECK: registers written, and not stored because nobody reads them
        returned = grew = False      # returned: nothing falls through to here
        pc = first_pc                # of the block being written

        def load(names, look=True):
            whole, word = sorted(n for n in names if n < 128), sorted(n - 128 for n in names if n > 127)
            if check and look is not None:
                for regs, macro in ((whole, "SPU_RC_FRESH"), (word, "SPU_RC_FRESH_W")):
                    if regs:
                        out.append(f"        {macro if look else 'SPU_RC_MAYBE'}(ctx, 0x{bits(regs) >> 64:X}ull, 0x{bits(regs) & (1 << 64) - 1:X}ull);")
            text = [f"g{n} = ctx->gpr[{n}];" for n in whole] + [f"w{n} = ctx->gpr[{n}]._u32[0];" for n in word]
            out.extend("        " + " ".join(text[i:i + 8]) for i in range(0, len(text), 8))

        def need(names, look=True):
            """Have these: a first word from the whole if that is here, the rest from the context."""
            nonlocal held
            new = names - held
            for n in new:
                if n < 128 and n + 128 in dirty:
                    raise ValueError(f"{name}: ${n} is wanted whole, and only its first word was made")
            text = [f"w{n - 128} = spu__w0(g{n - 128});" for n in sorted(new) if n - 128 in held]
            out.extend("        " + " ".join(text[i:i + 8]) for i in range(0, len(text), 8))
            load({n for n in new if n - 128 not in held}, look)
            held |= new

        def spill(k):
            a, b, c = 0, 0, 0
            text = []
            for n in sorted(dirty):
                if n < 128:
                    b |= 1 << n
                    text.append(f"ctx->gpr[{n}] = g{n};")
                else:
                    c |= 1 << n - 128
                    text.append(f"ctx->gpr[{n - 128}]._u32[0] = w{n - 128};")
            if check and (lost or dirty):
                a = bits(lost) & ~(b | c)
                out.append(f"        SPU_RC_STALE(ctx, 0x{a >> 64:X}ull, 0x{a & (1 << 64) - 1:X}ull, 0x{(b | c) >> 64:X}ull, 0x{(b | c) & (1 << 64) - 1:X}ull);")
                out.append(f"        SPU_RC_UPPER(ctx, 0x{c >> 64:X}ull, 0x{c & (1 << 64) - 1:X}ull, 0x{b >> 64:X}ull, 0x{b & (1 << 64) - 1:X}ull);")
            if text:
                out.append("        " + " ".join(text))

        def goes(label):
            nonlocal grew
            state = before[where[label]]
            to = {as_asked(state, n & 127) for n in dirty} - {None}
            if not to <= reach.setdefault(label, set()):
                reach[label] |= to
                grew = True
            have = {n for n in all_asked(state) if n in held or n - 128 in held}
            if label not in here:
                here[label] = have
                grew = True
            elif not here[label] <= have | reach[label] | wanted.get(label, set()):
                here[label] = here[label] & have
                grew = True
            need(reach[label] | wanted.get(label, set()) | here[label] & have, look=False)

        for k, (kind, s) in enumerate(items):
            state = before[k]
            dead = {n for n in dirty if not state[0] >> (n & 127) & 1}
            dirty -= dead
            lost |= {n & 127 for n in dead}

            def word(n):
                if n + 128 in held:
                    return f"w{n}"
                if n not in held:
                    need({n if state[1] >> n & 1 else n + 128})
                return f"w{n}" if n + 128 in held else f"spu__w0(g{n})"

            def vector(n):
                """Its first word in a vector, and who knows what beside it."""
                if n not in held and n + 128 not in held:
                    need({n if state[1] >> n & 1 else n + 128})
                return f"g{n}" if n in held else f"spu_rc_x(w{n})" if n else "spu_rc_link(w0)"

            def whole(n):
                need({n})
                return f"g{n}"

            def words_in(s):
                return re.sub(r"ctx->gpr\[(\d+)\]\._u(32|16)\[0\]", lambda m: word(int(m[1])) if m[2] == "32" else f"(uint16_t){word(int(m[1]))}", s)

            if kind == "label":
                if s.startswith("in_"):
                    pc = int(s[3:], 16)
                if not returned:
                    goes(s)
                else:
                    lost = set()
                asked = all_asked(state)
                dirty = set(reach.setdefault(s, set()))
                held = here.get(s, asked) | dirty | wanted.get(s, set())       # goes() sees to them all
                returned = False
                out.append(f"{s}:;")
                continue
            if kind == "fast":
                need({int(n) for n in re.findall(r"\bg(\d+)\b", s[0])})
                for n in s[1]:
                    held.discard(n + 128)
                    dirty.discard(n + 128)
                    dirty.add(n)
                if s[2]:
                    goes(f"in_{s[2]}")
                out.append("        " + s[0].replace("NEXT", f"in_{s[2]}"))
                continue
            if kind == "{":
                if PASSES.search(re.sub(r"\bspu_ls_\w+\(ctx", "", s)):
                    raise ValueError(f"{name}: context passed in a condition: {s}")
                if s.startswith("else"):
                    raise ValueError(f"{name}: else: {s}")
                need(early.get(k, set()))
                s = MORE.sub(lambda m: whole(int(m[1])), words_in(s))
                stack.append((bool(s), set(dirty), set(held), returned, k))
                if s:
                    lost_at.append(set(lost))
                out.append(f"        {s} {{")
                continue
            if kind == "}":
                if not stack:
                    raise ValueError(f"{name}: unbalanced braces")
                cond, was_dirty, had, was, opened = stack.pop()
                if cond:
                    lost = lost_at.pop() | (set() if returned else lost)
                    if returned:
                        dirty, held = was_dirty, had
                    else:
                        # What is changed on either way is kept as asked from here on, whichever way was taken.
                        to = {as_asked(state, n & 127) for n in dirty | was_dirty} - {None}
                        need(to)
                        missing = {n for n in to if n not in had}
                        if not missing <= early.get(opened, set()):
                            early.setdefault(opened, set()).update(missing)
                            grew = True
                        held = {n for n in held & had if n & 127 not in {x & 127 for x in to}} | to
                        dirty = to
                    returned = was
                out.append("        }")
                continue
            if not s:
                continue
            m = re.match(r"SPU_NEXT\(ctx, \w+, (\w+)\)$", s)
            if m:                    # a goto when nothing is pending, else on to the tail call after it
                goes(m[1])
                out.append(f"        {s.replace('SPU_NEXT', 'SPU_RC_GO' if quick and onward(items, k, pc, m[1]) else 'SPU_RC_LOOK')};")
                continue
            for kk, addr, count in reads_at.get(k, ()):
                t = w.sets[kk]
                if after[kk][0] >> t & 1 and not after[kk][1] >> t & 1:
                    out.append(f"        x{kk} = spu_rc_word(ls_, {words_in(addr)}, {words_in(count)});")
            t = w.sets[k]
            if t is not None:
                e = SET.match(s)[2]
                op = w.op[k]
                o = OP.match(e)
                args = o[2].split(", ") if o else []
                regs = [int(x) for x in GPR.findall(e)]
                if "p" in catch.get(k, ()):
                    out.append(f"        p{k} = {' + '.join(word(int(GPR.match(x)[1])) if GPR.match(x) else f'(uint32_t)({x})' for x in args)};")
                if "y" in catch.get(k, ()):
                    out.append(f"        y{k} = {word(regs[0])};")
                calls = passes(e)
                now = after[k][0] >> t & 1, after[k][1] >> t & 1
                if not now[0] and not calls:             # nobody reads it
                    held -= {t, t + 128}
                    dirty -= {t, t + 128}
                    lost.add(t)
                    continue
                made = None                              # (local, value)
                if not now[1]:
                    if k in w.turned:
                        at, addr, count = w.turned[k]
                        made = f"w{t}", f"x{k}" if at != k else f"spu_rc_word(ls_, {words_in(addr)}, {words_in(count)})"
                    elif op == "ls_read128":
                        made = f"w{t}", f"spu_rc_ls_word(ls_, {words_in(LOADED.match(e)[1])})"
                    elif op in ("shlqbyi", "rotqbyi") and not int(args[1], 0) & 3 and int(args[1], 0) & 31 < 16:
                        n, r = int(args[1], 0) & 31, regs[0]
                        if n:
                            made = f"w{t}", f"{whole(r)}._u32[{n // 4}]"
                        else:
                            made = (f"g{t}", vector(r)) if r in held and r + 128 not in held else (f"w{t}", word(r))
                    elif op in spu_lanes.BY_CONSTANT and spu_lanes.one_word(args, 0):
                        x, n = spu_lanes.one_word(args, 0)
                        r = int(GPR.match(x)[1])
                        made = f"w{t}", f"{whole(r)}._u32[{n}]" if n else word(r)
                    elif op in spu_lanes.PLAIN:
                        only = [r for r in regs if r in held and r + 128 not in held]
                        copy = op == "ori" and not int(args[1], 0)
                        if regs and len(only) == len(regs) and (op in spu_lanes.BITWISE or copy):
                            made = f"g{t}", vector(regs[0]) if copy else f"spu_{op}({', '.join(vector(r) for r in regs)})"
                        else:
                            made = f"w{t}", spu_lanes.PLAIN[op](*(word(int(GPR.match(x)[1])) if GPR.match(x) else x for x in args))
                if made is None:
                    all_of = (w.whole if now[1] else w.word if now[0] else w.none)[k][1]
                    if op == "ls_read128":
                        value = f"spu_rc_ls_read(ls_, {words_in(LOADED.match(e)[1])})"
                    else:
                        value = MORE.sub(lambda m: whole(int(m[1])) if all_of >> int(m[1]) & 1 else vector(int(m[1])), words_in(e))
                        if k in some and value.startswith(f"spu_{op}("):
                            value = f"spu_{op}_l({value[len(op) + 5:-1]}, {some[k] or 1})"
                    made = f"g{t}", value
                if calls and not (LATCH.search(e) or COMMAND.search(e)):
                    spill(k)
                    dirty = set()
                    lost = set()
                out.append(f"        {made[0]} = {made[1]};")
                if passes(e, True):
                    held = set()
                x = t if made[0][0] == "g" else t + 128
                held = held - {t, t + 128} | {x}
                dirty = dirty - {t, t + 128} | {x}
                lost.discard(t)
                returned = False
                continue
            if k in w.put:
                at = words_in(STORE.match(s)[1])
                for c, i in w.put[k]:
                    size = {"b": 1, "h": 2, "w": 4}[w.op[c][1]]
                    out.append(f"        spu_rc_put{size}(ls_, {at}, p{c}, y{i});")
                continue
            if w.save[k]:                                # for the caller, by as much as it asks for
                m = STORE.match(s)
                n = as_asked(state, int(m[2]))
                if n is not None:
                    if n not in held:
                        need({n}, look=False)
                    out.append(f"        spu_rc_ls_write(ls_, {words_in(m[1])}, {vector(int(m[2]))});")
                continue
            calls = [] if s.startswith("extern ") else [c for c in PASSES.findall(s) if c not in LS]
            leaves = re.search(r"\breturn\b", s) or any(c in ("SPU_DIRECT", "SPU_RET", "SPU_RET_REG") for c in calls)
            if s.startswith(("if ", "if(", "else", "do ", "while", "for ")) and (calls or leaves):
                raise ValueError(f"{name}: unbraced branch leaves: {s}")
            line = words_in(s)
            line = MORE.sub(lambda m: whole(int(m[1])) if w.none[k][1] >> int(m[1]) & 1 else vector(int(m[1])), line)
            for label in re.findall(r"\bgoto (\w+)", s):
                goes(label)
            latch = calls == ["spu_wrch"] and LATCH.search(s) or len(calls) == 1 and COMMAND.search(s)
            if (calls and not latch) or leaves:
                spill(k)
                if not leaves:
                    dirty = set()
                    lost = set()
            d = DIRECT.search(s)
            if d:
                line = line.replace("SPU_DIRECT(", "SPU_RC_ON(" if quick and onward(items, k, pc, d[2]) else "SPU_RC_BACK(")
            out.append(f"        {line.replace('spu_ls_write128(ctx, ', 'spu_rc_ls_write(ls_, ')};")
            if calls and not latch and not leaves and any(c not in KEEPS for c in calls):
                held = set()
            returned = bool(leaves) or s.startswith("goto ")
        if stack:
            raise ValueError(f"{name}: unbalanced braces")
        if not returned:
            spill(len(items) - 1)                        # flow() has everything read there
        return grew, out

    grew = True
    while grew:
        grew, text = emit()
    if eager:
        raise ValueError(f"{name}: a loop of FAST")      # function() has those
    used = set(re.findall(r"\b([gwxpy]\d+)\b", "\n".join(text)))
    head = ["        uint8_t* const ls_ = ctx->ls; (void)ls_;"]
    for kind, letters in (("u128", "g"), ("uint32_t", "wxpy")):
        names = sorted((n for n in used if n[0] in letters), key=lambda n: (n[0], int(n[1:])))
        head += [f"        {kind} " + ", ".join(names[i:i + 12]) + ";" for i in range(0, len(names), 12)]
    return head + text


def onward(items, k, pc, target):
    """Whether a transfer goes forward. SPU_DIRECT and SPU_NEXT look every time whether an interrupt or the driver
    wants the SPU, five loads and as many branches for a block of some fifteen instructions. An interrupt may
    as well come a few blocks later, and every loop has a transfer backwards, which looks. So does one that
    turned the interrupts on, and one that turned them off need not."""
    switched = [t[-1] for _, t in items[max(0, k - 4):k] if isinstance(t, str) and t.startswith("ctx->int_enable = ")]
    return switched[-1] == "0" if switched else int(target.rsplit("_", 1)[1], 16) > pc


def named(lines):
    found = (re.match(r"void (\w+_spu_func_([0-9A-F]{8}))\(spu_context\* ctx\) \{$", l) for l in lines)
    return {int(m[2], 16): m[1] for m in found if m}


CONSTANTS = {}                       # job_image() of the module at hand


def lanes(functions, words):
    """The functions, with what spu_lanes can say in simpler words, and its analysis of the module."""
    # Jumps to a constant after all: how the compiler's library turns interrupts on and off.
    for f, (pc, r) in switches(functions, words)[4].items():
        to = next(g for g in functions if int(g.rsplit("_", 1)[1], 16) == pc)
        old = re.compile(r"((?:ctx->int_enable = [01]; )?)ctx->pc = ctx->gpr\[%d\]\._u32\[0\]; (?:SPU_RC_JUMP\(ctx\); )?"
                         r"g_spu_trampoline_fn = spu_indirect_branch; return;" % r)
        go = f"{{ SPU_DIRECT(ctx, 0x{pc:X}, {to}); }}"
        functions = {**functions, f: [old.sub(lambda m: (f"if (ctx->irq_saved) {{ {m[0]} }} " if "= 1" in m[1] else "") + m[1] + go, l)
                                      for l in functions[f]]}
    at = {int(f.rsplit("_", 1)[1], 16): f for f in functions}
    entered = {at[w] for w in words.values() if w in at} | {at[min(at)]}
    gone = set()
    for f, body in functions.items():
        text = "\n".join(body)
        gone |= {m[2] for m in DIRECT.finditer(text)}
        entered |= set(re.findall(r"\b(\w+_spu_func_\w+)\(ctx\)", text))
        entered |= {at[int(x or y or z, 0) & 0x3FFFF] for x, y, z in
                    re.findall(r"\bspu_ila\((0x[0-9A-Fa-f]+|\d+)\)|\bspu_drain_call\(ctx, (0x[0-9A-Fa-f]+|\d+)|\bspu_iohl\([^,]*, (0x[0-9A-Fa-f]+|\d+)\)", text)
                    if int(x or y or z, 0) & 0x3FFFF in at}
    functions = spu_lanes.controls(functions, itemize, entered | set(functions) - gone, passes, {} if os.environ.get("SPU_RC_NOPOOL") else {**CONSTANTS, **words},
                                   lambda body: shape(body) in FAST_AT)
    name = next(iter(functions)).split("_spu_func_")[0]
    return functions, spu_lanes.analysis(functions, words, flow, itemize, switches(functions, words)[:4], CLOSED(name))


RETURN_BY = re.compile(r"SPU_RET_REG\(ctx, (\d+)\);")


def jumps_not_returns(text):
    """The lift takes any bi but through $0 for a return, for compilers that link some calls through another register.
    In a whole program where no call does that, it is a switch."""
    linked = {m for l in text.split("\n") if "spu_drain_call(" in l for m in re.findall(r"ctx->gpr\[(\d+)\] = spu_link\(", l)}
    return RETURN_BY.sub(lambda m: m[0] if m[1] in linked else
                         f"ctx->pc = ctx->gpr[{m[1]}]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;", text)


def rewrite(text, words=None):
    out = []
    first = re.search(r"^void (\w+)_spu_func_", text, re.M)
    if first and CLOSED(first[1]):
        text = jumps_not_returns(text)
    lines = text.split("\n")
    static_switches(lines, named(lines))
    table = indirect(lines, named(lines))
    last = max([i for i, l in enumerate(lines) if l.startswith("#include")], default=0)
    functions = {}
    for i, line in enumerate(lines):
        if HEAD.match(line):
            functions[re.search(r"void (\w+)", line)[1]] = lines[i + 1:lines.index("}", i)]
    by_word = words and LIVE.match(next(iter(functions), "")) and not os.environ.get("SPU_RC_NOLIVE") and not os.environ.get("SPU_RC_NOWORD")
    if by_word:
        functions, known = lanes(functions, words)
        if os.environ.get("SPU_RC_CHECK") and known.closed:
            # 0x4000: not one that spu_lanes expects a pointer to
            unlooked = {int(f.rsplit("_", 1)[1], 16) for f in functions if f not in known.listed}
            lo = next((int(l.split()[2].rstrip("u"), 16) for l in table if l.startswith("#define SPU_RC_LO")), 0)
            table = [re.sub(r"\[(\d+)\] = (\d+),", lambda m: f"[{m[1]}] = {int(m[2]) | (0x4000 if lo + 4 * int(m[1]) in unlooked else 0)},", l) for l in table]
    merged = {} if os.environ.get("SPU_RC_NOMERGE") else merge(functions)
    alive = None if by_word else liveness(functions, words) if not os.environ.get("SPU_RC_NOLIVE") and LIVE.match(next(iter(functions), "")) else None
    if alive and REGION_LINES and not os.environ.get("SPU_RC_NOMERGE"):
        merged.update(regions(functions, *entered(functions, words, alive)))
    i = 0
    while i < len(lines):
        line = lines[i]
        if HEAD.match(line):
            j = lines.index("}", i)
            f = re.search(r"void (\w+)", line)[1]
            out.append(line)
            b = merged.get(f, functions[f])
            only = os.environ.get("SPU_RC_WORDS")        # lo-hi: just the functions there, to look for a mistake
            at = int(f.rsplit("_", 1)[1], 16)
            fit = by_word and shape(b) not in FAST and (not only or int(only.split("-")[0], 16) <= at < int(only.split("-")[1], 16))
            out += function_by_word(b, line, known) if fit else function(b, line, alive)
            out.append("}")
            i = j + 1
            continue
        if "ctx->gpr" in line:
            raise ValueError(f"register use outside a function: {line}")
        out.append(line)
        if line.startswith('#include "spu_helpers.h"'):
            out.append('#include "spu_regcache.h"')
        if i == last:
            out += table
        i += 1
    return "\n".join(out)


def main():
    global HOME
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    HOME = src.parent.parent
    if sys.argv[3:] == ["--switches"]:       # for the test: the lift with only static_switches applied
        lines = src.read_text().split("\n")
        static_switches(lines, named(lines))
        new = "\n".join(lines)
    else:
        CONSTANTS.update(job_image(src))
        new = rewrite(src.read_text(), None if os.environ.get("SPU_RC_NOLIVE") else image(src))
    if not dst.exists() or dst.read_text() != new:
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_text(new)


if __name__ == "__main__":
    main()
