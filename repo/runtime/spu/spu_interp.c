/* spu_interp.c — SPU interpreter core. See spu_interp.h.
 *
 * Decode tables are generated from the validated Python decoder
 * (tools/gen_spu_interp.py -> spu_interp_tables.inc); execute calls the SAME
 * spu_<mnemonic> helpers the lifter emits, so interpreted and lifted code are
 * bit-identical. Uncommon opcodes trap loudly (never silently wrong).
 */
#include <time.h>
#include "spu_interp.h"
#include "spu_helpers.h"
extern int spu_taskset_force_hle(const spu_context*);   /* spu_channels.c */
#include <stdio.h>
#include <stdlib.h>

/* Channel ABI (runtime/spu/spu_channels.c); the lifter emits these same protos
 * into each generated spu_recomp.h — declared here to stay header-independent. */
u128 spu_rdch(spu_context* ctx, uint32_t channel);
void spu_wrch(spu_context* ctx, uint32_t channel, u128 value);
uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel);

#include "spu_interp_tables.inc"   /* spu_op enum, spu_op_name[], spu_dec_* */

/* Work descriptor for the next SYS_SPU_THREAD_STOP_RECEIVE_EVENT service, set
 * by the event-port send that wakes a sim SPU. Single-slot: dispatch is
 * synchronous -- the sending PPU thread runs the SPU inline. */
uint32_t g_spu_pending_evt[3];
int      g_spu_pending_evt_valid;

/* ---- decode: 32-bit insn -> fields (mirrors spu_disasm.spu_decode order) ---- */
typedef struct {
    spu_op   op;
    uint8_t  rt, ra, rb, rc, ch;
    int32_t  imm;     /* sign/zero-extended immediate or shift, per format */
    uint32_t tgt;     /* absolute LS branch target (br-family) */
} spu_ins;

static int32_t sx(uint32_t v, int bits) {
    uint32_t m = 1u << (bits - 1);
    return (int32_t)((v ^ m) - m);
}

static void spu_decode1(uint32_t insn, uint32_t pc, spu_ins* d) {
    uint32_t op4 = (insn >> 28) & 0xF,  op7 = (insn >> 25) & 0x7F;
    uint32_t op8 = (insn >> 24) & 0xFF, op9 = (insn >> 23) & 0x1FF;
    uint32_t op10 = (insn >> 22) & 0x3FF, op11 = (insn >> 21) & 0x7FF;
    d->rt = insn & 0x7F; d->ra = (insn >> 7) & 0x7F;
    d->rb = (insn >> 14) & 0x7F; d->rc = (insn >> 21) & 0x7F;
    d->ch = (insn >> 7) & 0x7F; d->imm = 0; d->tgt = 0;
    int32_t i10 = sx((insn >> 14) & 0x3FF, 10);
    int32_t i16 = sx((insn >> 7) & 0xFFFF, 16);
    uint32_t i18 = (insn >> 7) & 0x3FFFF;

    /* RRR (4) */
    if ((d->op = spu_dec_rrr(op4)) != SPU_word) return;
    /* RI18 (7) */
    if ((d->op = spu_dec_ri18(op7)) != SPU_word) {
        d->imm = (d->op == SPU_ila) ? (int32_t)i18 : (int32_t)(i18 & 0xFFFF);
        return;
    }
    /* RI16 (9) — before RI10 (shared top-8-bit opcodes) */
    if ((d->op = spu_dec_ri16(op9)) != SPU_word) {
        switch (d->op) {
        case SPU_lqa: case SPU_stqa: d->tgt = ((uint32_t)(i16 & 0xFFFF) << 2) & 0x3FFF0; break;
        case SPU_lqr: case SPU_stqr: d->tgt = ((uint32_t)(i16 * 4) + pc) & 0x3FFF0; break;
        case SPU_br: case SPU_brsl: case SPU_brz: case SPU_brnz:
        case SPU_brhz: case SPU_brhnz: d->tgt = ((uint32_t)(i16 * 4) + pc) & 0x3FFFF; break;
        case SPU_bra: case SPU_brasl: d->tgt = ((uint32_t)(i16 * 4)) & 0x3FFFF; break;
        case SPU_il: d->imm = i16; break;
        default: d->imm = (int32_t)(i16 & 0xFFFF); break; /* ilh/ilhu/iohl */
        }
        return;
    }
    /* channel ops (op11) — before RI10 (wrch/shli op8 clash) */
    if (op11 == 0x00D) { d->op = SPU_rdch;   return; }
    if (op11 == 0x10D) { d->op = SPU_wrch;   return; }
    if (op11 == 0x00F) { d->op = SPU_rchcnt; return; }
    /* RI10 (8) */
    if ((d->op = spu_dec_ri10(op8)) != SPU_word) {
        d->imm = (d->op == SPU_lqd || d->op == SPU_stqd) ? (i10 << 4) : i10;
        return;
    }
    /* RI8 (10) float<->int conversions */
    if ((d->op = spu_dec_ri8(op10)) != SPU_word) { d->imm = (insn >> 14) & 0xFF; return; }
    /* RR (11) */
    if ((d->op = spu_dec_rr(op11)) != SPU_word) {
        if (d->op == SPU_stop) d->imm = insn & 0x3FFF;
        return;
    }
    /* RI7 (11) rotate/shift/gen-control immediates */
    if ((d->op = spu_dec_ri7(op11)) != SPU_word) {
        d->imm = spu_ri7_unsigned(d->op) ? d->rb : sx(d->rb, 7);
        return;
    }
    /* LSX (redundant with RR's lqx/stqx, kept for order-parity) */
    if ((d->op = spu_dec_lsx(op11)) != SPU_word) return;
    d->op = SPU_word;
}

/* spu_lifted_lookup() is defined by spu_fn_registry.c (the single owner of the
 * lifted-function table + eviction). Declared in spu_interp.h. */

/* ---- execute one instruction; returns 1 if the SPU stopped ---- */
#define A   (ctx->gpr[d.ra])
#define B   (ctx->gpr[d.rb])
#define T   (ctx->gpr[d.rt])          /* also the 3rd source in RRR */
#define DST (ctx->gpr[d.rt])          /* default destination */
#define DSTC (ctx->gpr[d.rc])         /* RRR destination */
#define I   (d.imm)
#define PREF(r) ((r)._u32[0])

#ifdef SPU_RC_CHECKED
/* SPU_RC_CHECK=1 (tools/spu_regcache.py) in interpreted code: an instruction that reads a register which the lifted code
 * before it left unstored. The stubs at the top of local store save and restore all of them, whatever they hold. */
extern __thread uint64_t g_spu_rc_stale[2], g_spu_rc_upper[2];
static void spu_rc_check_ins(spu_context* ctx, uint32_t pc, uint32_t w)
{
    const uint32_t op4 = w >> 28, op7 = w >> 25, op8 = w >> 24, op9 = w >> 23, op11 = w >> 21;
    const int rt = w & 0x7F, ra = w >> 7 & 0x7F, rb = w >> 14 & 0x7F, rc = w >> 21 & 0x7F;
    int in[3] = { -1, -1, -1 }, out = -1;
    if (pc >= 0x3F000u) return;
    if (op4 == 8 || op4 >= 0xB) { in[0] = ra; in[1] = rb; in[2] = rt; out = rc; }
    else if (op7 == 0x21) out = rt;
    else if (op7 == 0x08 || op7 == 0x09 || op9 == 0x060 || op9 == 0x064) return;
    else if (op9 == 0x040 || op9 == 0x041 || op9 == 0x042 || op9 == 0x044 || op9 == 0x046 || op9 == 0x047) in[0] = rt;
    else if (op9 == 0x061 || op9 == 0x062 || op9 == 0x065 || op9 == 0x066 || op9 == 0x067 || (op9 >= 0x081 && op9 <= 0x083)) out = rt;
    else if (op9 == 0x0C1) { in[0] = rt; out = rt; }
    else if (op11 == 0x00D || op11 == 0x00F) out = rt;
    else if (op11 == 0x10D) in[0] = rt;
    else if (op11 <= 0x003 || op11 == 0x201 || op11 == 0x1AA || op11 == 0x1AC || op11 == 0x140) return;
    else if (op11 == 0x1A8) in[0] = ra;
    else if (op11 == 0x1A9 || op11 == 0x1AB) { in[0] = ra; out = rt; }
    else if (op11 >= 0x128 && op11 <= 0x12B) { in[0] = ra; in[1] = rt; }
    else if (op8 == 0x24) { in[0] = ra; in[1] = rt; }
    else if (op8 == 0x4F || op8 == 0x5F || op8 == 0x7F) in[0] = ra;
    else if (op8 == 0x34 || (op8 >= 0x04 && op8 <= 0x06) || op8 == 0x0C || op8 == 0x0D || (op8 >= 0x14 && op8 <= 0x16) || op8 == 0x1C || op8 == 0x1D ||
             (op8 >= 0x44 && op8 <= 0x46) || (op8 >= 0x4C && op8 <= 0x4E) || (op8 >= 0x5C && op8 <= 0x5E) || op8 == 0x74 || op8 == 0x75 ||
             (op8 >= 0x7C && op8 <= 0x7E)) { in[0] = ra; out = rt; }
    else if (op11 == 0x144) { in[0] = ra; in[1] = rb; in[2] = rt; }
    else if ((op11 >= 0x340 && op11 <= 0x343) || op11 == 0x346 || op11 == 0x34E || (op11 >= 0x35C && op11 <= 0x35F)) { in[0] = ra; in[1] = rb; in[2] = rt; out = rt; }
    else if ((op11 >= 0x078 && op11 <= 0x07F) || (op11 >= 0x1F4 && op11 <= 0x1FF) || (op11 >= 0x1B0 && op11 <= 0x1BF) || op11 == 0x2A5 || op11 == 0x2A6 ||
             op11 == 0x2AE || op11 == 0x2B4 || op11 == 0x2B6 || (op11 >= 0x3B0 && op11 <= 0x3B9)) { in[0] = ra; out = rt; }
    else { in[0] = ra; in[1] = rb; out = rt; }
    for (int i = 0; i < 3; i++) if (in[i] >= 0 && g_spu_rc_stale[in[i] < 64] >> (in[i] & 63) & 1) {
        static uint32_t seen[1024]; static _Atomic int n;
        const uint32_t key = (uint32_t)in[i] << 18 | pc; int k = 0;
        while (k < n && k < 1024 && seen[k] != key) k++;
        if (k == n && k < 1024) { seen[n++ & 1023] = key;
            fprintf(stderr, "[rc-stale] image %d, the interpreter at 0x%05X (%08X) reads $%d, not stored by who ran before it (lr 0x%05X)\n",
                    ctx->image_id, pc, w, in[i], ctx->gpr[0]._u32[0] & SPU_LS_MASK); }
    }
    if (out >= 0) { g_spu_rc_stale[out < 64] &= ~(1ull << (out & 63)); g_spu_rc_upper[out < 64] &= ~(1ull << (out & 63)); }
}
#endif
static int spu_step(spu_context* ctx) {
    uint32_t pc = ctx->pc, m = pc & SPU_LS_MASK;
    const uint8_t* p = ctx->ls;
    uint32_t insn = ((uint32_t)p[m] << 24) | ((uint32_t)p[m+1] << 16)
                  | ((uint32_t)p[m+2] << 8) | p[m+3];
#ifdef SPU_RC_CHECKED
    if (g_spu_rc_stale[0] | g_spu_rc_stale[1] | g_spu_rc_upper[0] | g_spu_rc_upper[1]) spu_rc_check_ins(ctx, m, insn);
#endif
    spu_ins d; spu_decode1(insn, pc, &d);
    uint32_t next = (pc + 4) & 0x3FFFC;

    switch (d.op) {
    /* immediates / loads */
    case SPU_il:  DST = spu_il(I); break;
    case SPU_ilh: DST = spu_ilh((uint16_t)I); break;
    case SPU_ilhu: DST = spu_splat_u32((uint32_t)I << 16); break;
    case SPU_ila:  DST = spu_splat_u32((uint32_t)I & 0x3FFFF); break;
    case SPU_iohl: DST = spu_ori(DST, (int32_t)((uint32_t)I & 0xFFFF)); break;
    case SPU_fsmbi: DST = spu_fsmbi(I); break;
    case SPU_lqd: case SPU_lqx: case SPU_lqa: case SPU_lqr: {
        uint32_t a = (d.op==SPU_lqd) ? PREF(A)+ (uint32_t)I
                   : (d.op==SPU_lqx) ? PREF(A)+PREF(B) : d.tgt;
        DST = spu_ls_read128(ctx, a); break; }
    case SPU_stqd: case SPU_stqx: case SPU_stqa: case SPU_stqr: {
        uint32_t a = (d.op==SPU_stqd) ? PREF(A)+ (uint32_t)I
                   : (d.op==SPU_stqx) ? PREF(A)+PREF(B) : d.tgt;
        spu_ls_write128(ctx, a, DST); break; }
    /* integer arithmetic */
    case SPU_a:  DST = spu_a(A,B); break;
    case SPU_ai: DST = spu_ai(A,I); break;
    case SPU_sf: DST = spu_sf(A,B); break;
    case SPU_sfi:DST = spu_sfi(A,I); break;
    case SPU_ah: DST = spu_ah(A,B); break;
    case SPU_ahi:DST = spu_ahi(A,I); break;
    case SPU_sfh:DST = spu_sfh(A,B); break;
    case SPU_sfhi:DST = spu_sfhi(A,I); break;
    case SPU_addx: DST = spu_addx(A,B,DST); break;
    case SPU_sfx:  DST = spu_sfx(A,B,DST); break;
    case SPU_cg:   DST = spu_cg(A,B); break;
    case SPU_cgx:  DST = spu_cgx(A,B,DST); break;
    case SPU_mpyi: DST = spu_mpyi(A,I); break;
    case SPU_mpyui: DST = spu_mpyui(A,I); break;
    /* logical */
    case SPU_and: DST = spu_and(A,B); break;
    case SPU_or:  DST = spu_or(A,B); break;
    case SPU_xor: DST = spu_xor(A,B); break;
    case SPU_nand:DST = spu_nand(A,B); break;
    case SPU_nor: DST = spu_nor(A,B); break;
    case SPU_andc:DST = spu_andc(A,B); break;
    case SPU_orc: DST = spu_orc(A,B); break;
    case SPU_eqv: DST = spu_eqv(A,B); break;
    case SPU_andi:DST = spu_andi(A,I); break;
    case SPU_ori: DST = spu_ori(A,I); break;
    case SPU_xori:DST = spu_xori(A,I); break;
    case SPU_andbi:DST = spu_andbi(A,I); break;
    case SPU_andhi:DST = spu_andhi(A,I); break;
    case SPU_orhi: DST = spu_orhi(A,I); break;
    case SPU_orbi: DST = spu_orbi(A,I); break;
    case SPU_xorhi:DST = spu_xorhi(A,I); break;
    case SPU_xorbi:DST = spu_xorbi(A,I); break;
    case SPU_orx:  DST = spu_orx(A); break;
    /* compares */
    case SPU_ceq: DST = spu_ceq(A,B); break;
    case SPU_ceqh:DST = spu_ceqh(A,B); break;
    case SPU_ceqb:DST = spu_ceqb(A,B); break;
    case SPU_ceqi:DST = spu_ceqi(A,I); break;
    case SPU_cgt: DST = spu_cgt(A,B); break;
    case SPU_cgth:DST = spu_cgth(A,B); break;
    case SPU_cgtb:DST = spu_cgtb(A,B); break;
    case SPU_cgti:DST = spu_cgti(A,I); break;
    case SPU_clgt: DST = spu_clgt(A,B); break;
    case SPU_clgth:DST = spu_clgth(A,B); break;
    case SPU_clgtb:DST = spu_clgtb(A,B); break;
    case SPU_clgti:DST = spu_clgti(A,I); break;
    /* shifts / rotates */
    case SPU_shl:  DST = spu_shl(A,B); break;
    case SPU_shli: DST = spu_shli(A,I); break;
    case SPU_shlh: DST = spu_shlh(A,B); break;
    case SPU_shlhi:DST = spu_shlhi(A,I); break;
    case SPU_rot:  DST = spu_rot(A,B); break;
    case SPU_roti: DST = spu_roti(A,I); break;
    case SPU_rotm: DST = spu_rotm(A,B); break;
    case SPU_rotmi:DST = spu_rotmi(A,I); break;
    case SPU_rotma:DST = spu_rotma(A,B); break;
    case SPU_rotmai:DST = spu_rotmai(A,I); break;
    case SPU_roth: DST = spu_roth(A,B); break;
    case SPU_rothi:DST = spu_rothi(A,I); break;
    case SPU_shlqbi: DST = spu_shlqbi(A,B); break;
    case SPU_shlqbii:DST = spu_shlqbii(A,I); break;
    case SPU_shlqby: DST = spu_shlqby(A,B); break;
    case SPU_shlqbyi:DST = spu_shlqbyi(A,I); break;
    case SPU_rotqbi: DST = spu_rotqbi(A,B); break;
    case SPU_rotqbii:DST = spu_rotqbii(A,I); break;
    case SPU_rotqby: DST = spu_rotqby(A,B); break;
    case SPU_rotqbyi:DST = spu_rotqbyi(A,I); break;
    case SPU_rotqmby: DST = spu_rotqmby(A,B); break;
    case SPU_rotqmbyi:DST = spu_rotqmbyi(A,I); break;
    /* select / shuffle / masks / bitcount (RRR: dest=rc, srcs=ra,rb,rt) */
    case SPU_selb:  DSTC = spu_selb(A,B,T); break;
    case SPU_shufb: DSTC = spu_shufb(A,B,T); break;
    case SPU_fsm:  DST = spu_fsm(A); break;
    case SPU_fsmb: DST = spu_fsmb(A); break;
    case SPU_fsmh: DST = spu_fsmh(A); break;
    case SPU_gb:   DST = spu_gb(A); break;
    case SPU_gbb:  DST = spu_gbb(A); break;
    case SPU_gbh:  DST = spu_gbh(A); break;
    case SPU_clz:  DST = spu_clz(A); break;
    case SPU_cntb: DST = spu_cntb(A); break;
    /* gen-controls for insertion */
    case SPU_cbd: DST = spu_cbd(A,I); break;
    case SPU_chd: DST = spu_chd(A,I); break;
    case SPU_cwd: DST = spu_cwd(A,I); break;
    case SPU_cdd: DST = spu_cdd(A,I); break;
    case SPU_cbx: DST = spu_cbx(A,B); break;
    case SPU_chx: DST = spu_chx(A,B); break;
    case SPU_cwx: DST = spu_cwx(A,B); break;
    case SPU_cdx: DST = spu_cdx(A,B); break;
    /* multiply */
    case SPU_mpy:  DST = spu_mpy(A,B); break;
    case SPU_mpyu: DST = spu_mpyu(A,B); break;
    case SPU_mpyh: DST = spu_mpyh(A,B); break;
    case SPU_mpya: DSTC = spu_mpya(A,B,T); break;
    /* sign-extend */
    case SPU_xsbh: DST = spu_xsbh(A); break;
    case SPU_xshw: DST = spu_xshw(A); break;
    case SPU_xswd: DST = spu_xswd(A); break;
    /* float */
    case SPU_fa: DST = spu_fa(A,B); break;
    case SPU_fs: DST = spu_fs(A,B); break;
    case SPU_fm: DST = spu_fm(A,B); break;
    case SPU_fcgt: DST = spu_fcgt(A,B); break;
    case SPU_fceq: DST = spu_fceq(A,B); break;
    case SPU_cflts: DST = spu_cflts(A,I); break;
    case SPU_cfltu: DST = spu_cfltu(A,I); break;
    case SPU_csflt: DST = spu_csflt(A,I); break;
    case SPU_cuflt: DST = spu_cuflt(A,I); break;
    case SPU_frest:  DST = spu_frest(A); break;
    case SPU_frsqest:DST = spu_frsqest(A); break;
    case SPU_fi:     DST = spu_fi(A,B); break;
    case SPU_fcmgt:  DST = spu_fcmgt(A,B); break;
    case SPU_fcmeq:  DST = spu_fcmeq(A,B); break;
    case SPU_fesd:   DST = spu_fesd(A); break;
    case SPU_frds:   DST = spu_frds(A); break;
    case SPU_fma:  DSTC = spu_fma(A,B,T); break;    /* RRR: dest=rc */
    case SPU_fms:  DSTC = spu_fms(A,B,T); break;
    case SPU_fnms: DSTC = spu_fnms(A,B,T); break;
    /* immediate byte/halfword compares */
    case SPU_ceqbi: DST = spu_ceqbi(A,I); break;
    case SPU_cgtbi: DST = spu_cgtbi(A,I); break;
    case SPU_clgtbi:DST = spu_clgtbi(A,I); break;
    case SPU_ceqhi: DST = spu_ceqhi(A,I); break;
    case SPU_cgthi: DST = spu_cgthi(A,I); break;
    case SPU_clgthi:DST = spu_clgthi(A,I); break;
    /* integer / byte extras */
    case SPU_bg:    DST = spu_bg(A,B); break;
    case SPU_bgx:   DST = spu_bgx(A,B,DST); break;   /* RR: rt is accumulator + dest */
    case SPU_absdb: DST = spu_absdb(A,B); break;
    case SPU_avgb:  DST = spu_avgb(A,B); break;
    case SPU_sumb:  DST = spu_sumb(A,B); break;
    case SPU_mpys:  DST = spu_mpys(A,B); break;
    case SPU_mpyhh: DST = spu_mpyhh(A,B); break;
    case SPU_mpyhhu:DST = spu_mpyhhu(A,B); break;
    case SPU_mpyhha: DST = spu_mpyhha(A,B,DST); break;   /* RR (0x346): rt is accumulator + dest, NOT RRR */
    case SPU_mpyhhau:DST = spu_mpyhhau(A,B,DST); break;
    /* rotate / shift extras */
    case SPU_rothm:    DST = spu_rothm(A,B); break;
    case SPU_rothmi:   DST = spu_rothmi(A,I); break;
    case SPU_rotmah:   DST = spu_rothma(A,B); break;
    case SPU_rotmahi:  DST = spu_rotmahi(A,I); break;
    case SPU_rotqmbi:  DST = spu_rotqmbi(A,B); break;
    case SPU_rotqmbii: DST = spu_rotqmbii(A,(int)I); break;
    case SPU_rotqbybi: DST = spu_rotqbybi(A,B); break;
    case SPU_rotqmbybi:DST = spu_rotqmbybi(A,B); break;
    case SPU_shlqbybi: DST = spu_shlqbybi(A,B); break;
    /* channels */
    case SPU_wrch: spu_wrch(ctx, d.ch, DST); break;
    case SPU_rdch: DST = spu_rdch(ctx, d.ch); break;
    case SPU_rchcnt: DST = spu_pref_u32(spu_rchcnt(ctx, d.ch)); break;   /* count in the preferred word, rest zero (as the lifter) */
    /* hints / no-ops */
    case SPU_nop: case SPU_lnop: case SPU_sync: case SPU_dsync:
    case SPU_hbr: case SPU_hbra: case SPU_hbrr: case SPU_mtspr:
    case SPU_fscrwr: break;
    case SPU_mfspr: DST = spu_mfspr(A); break;      /* SPRs read as zero */
    case SPU_fscrrd: DST = spu_fscrrd(A); break;    /* FPSCR reads as zero */
    /* double precision */
    case SPU_dfa:  DST = spu_dfa(A,B); break;
    case SPU_dfs:  DST = spu_dfs(A,B); break;
    case SPU_dfm:  DST = spu_dfm(A,B); break;
    case SPU_dfma: DST = spu_dfma(A,B,DST); break;   /* RR: rt is accumulator + dest */
    case SPU_dfms: DST = spu_dfms(A,B,DST); break;
    case SPU_dfnms:DST = spu_dfnms(A,B,DST); break;
    case SPU_dfnma:DST = spu_dfnma(A,B,DST); break;
    case SPU_dfceq:  DST = spu_dfceq(A,B); break;
    case SPU_dfcgt:  DST = spu_dfcgt(A,B); break;
    case SPU_dfcmeq: DST = spu_dfcmeq(A,B); break;
    case SPU_dfcmgt: DST = spu_dfcmgt(A,B); break;
    case SPU_dftsv:  DST = spu_dftsv(A, (int32_t)(d.rb & 0x7F)); break;   /* I7 sits in the rb field */
    /* control flow */
    case SPU_br: case SPU_bra: next = d.tgt; break;
    case SPU_brsl: case SPU_brasl: DST = spu_link((pc + 4) & 0x3FFFC); next = d.tgt;
        { extern void spu_trace_call(uint32_t,uint32_t); spu_trace_call(pc, d.tgt); } break;
    case SPU_brz:  if (PREF(DST) == 0) next = d.tgt; break;
    case SPU_brnz: if (PREF(DST) != 0) next = d.tgt; break;
    case SPU_brhz: if ((PREF(DST) & 0xFFFF) == 0) next = d.tgt; break;
    case SPU_brhnz:if ((PREF(DST) & 0xFFFF) != 0) next = d.tgt; break;
    /* Every taken indirect branch (bi, bisl, bisled, iret and the conditional
     * bi* forms) carries the interrupt enable/disable bits (E = 0x40000 sets
     * int_enable, D = 0x80000 clears it), exactly as the lifter decodes them. */
    #define SPU_IED_BITS() do { \
        if (insn & 0x40000u) ctx->int_enable = 1; \
        else if (insn & 0x80000u) ctx->int_enable = 0; \
    } while (0)
    case SPU_bi:   next = PREF(A) & 0x3FFFC; SPU_IED_BITS(); break;
    case SPU_bisl: { uint32_t tg = PREF(A) & 0x3FFFC;   /* read ra BEFORE the link write: rt may alias ra */
        DST = spu_link((pc + 4) & 0x3FFFC); next = tg; SPU_IED_BITS(); break; }
    case SPU_bisled: { uint32_t tg = PREF(A) & 0x3FFFC;   /* branch when an enabled event is pending */
        DST = spu_link((pc + 4) & 0x3FFFC);
        if ((__atomic_load_n(&ctx->event_status, __ATOMIC_ACQUIRE) & ctx->event_mask) != 0) {
            next = tg;
            SPU_IED_BITS(); }   /* E/D effective when taken, like the lift */
        break; }
    case SPU_iret: next = ctx->srr0 & 0x3FFFC;
        /* The handler preserves every register: on a return to the point the
         * interrupt was taken, restore the register file saved there. The
         * lifted dispatch path does this in spu_irq_regs_maybe_restore; an iret
         * executed here has to as well, or the snapshot stays armed and later
         * lands on an unrelated dispatch. */
        SPU_IED_BITS();
        if (ctx->irq_saved && next == (ctx->irq_resume_pc & SPU_LS_MASK)) {
            memcpy(ctx->gpr, ctx->irq_gpr, sizeof ctx->irq_gpr);
            ctx->irq_saved = 0;
        }
        break;
    case SPU_biz:  if (PREF(DST) == 0) { next = PREF(A) & 0x3FFFC; SPU_IED_BITS(); } break;
    case SPU_binz: if (PREF(DST) != 0) { next = PREF(A) & 0x3FFFC; SPU_IED_BITS(); } break;
    case SPU_bihz: if ((PREF(DST) & 0xFFFF) == 0) { next = PREF(A) & 0x3FFFC; SPU_IED_BITS(); } break;
    case SPU_bihnz:if ((PREF(DST) & 0xFFFF) != 0) { next = PREF(A) & 0x3FFFC; SPU_IED_BITS(); } break;
    case SPU_stop: case SPU_stopd:
        ctx->pc = next; ctx->stop_code = (d.op == SPU_stopd) ? 0x3FFFu : (uint32_t)I;   /* stopd carries no code field: RPCS3 reports 0x3FFF */
        ctx->status = SPU_STATUS_STOPPED_BY_STOP; return 1;
    /* conditional halts (assertions): stop the SPU when the condition holds,
     * else continue. The preferred word of ra is compared. */
    case SPU_heq: case SPU_heqi: case SPU_hgt: case SPU_hgti:
    case SPU_hlgt: case SPU_hlgti: {
        uint32_t a = PREF(A), rhs = (d.op==SPU_heq||d.op==SPU_hgt||d.op==SPU_hlgt) ? PREF(B) : (uint32_t)I;
        int hit = (d.op==SPU_heq||d.op==SPU_heqi)   ? (a == rhs)
                : (d.op==SPU_hgt||d.op==SPU_hgti)   ? ((int32_t)a > (int32_t)rhs)
                :                                     (a > rhs);      /* hlgt/hlgti */
        if (hit) { extern void spu_trace_dump(uint32_t); spu_trace_dump(pc);
                   ctx->pc = pc; ctx->stop_code = 0x1000; ctx->status = SPU_STATUS_STOPPED_BY_HALT; return 1; }
        break; }
    default:
        fprintf(stderr, "[spu_interp] unimplemented op '%s' (0x%08X) at LS 0x%05X\n",
                d.op < SPU_OP_COUNT ? spu_op_name[d.op] : "?", insn, pc);
        ctx->pc = pc; ctx->status = SPU_STATUS_STOPPED_BY_HALT; return 1;
    }
    ctx->pc = next;
    return 0;
}

uint32_t g_spu_interp_last_pc = 0;
uint64_t g_spu_interp_steps   = 0;

/* Call-trace ring buffer for diagnosing SPU asserts (env SPU_CALLTRACE). */
#define SPU_TRACE_N 32
static struct { uint32_t from, to; } s_trace[SPU_TRACE_N];
static unsigned s_trace_i = 0;
void spu_trace_call(uint32_t from, uint32_t to) {
    s_trace[s_trace_i % SPU_TRACE_N].from = from;
    s_trace[s_trace_i % SPU_TRACE_N].to   = to;
    s_trace_i++;
}
void spu_trace_dump(uint32_t at) {
    if (!getenv("SPU_CALLTRACE")) return;
    fprintf(stderr, "[SPU-TRACE] halt at LS 0x%05X; last %d calls (from->to):\n", at, SPU_TRACE_N);
    unsigned n = s_trace_i < SPU_TRACE_N ? s_trace_i : SPU_TRACE_N;
    for (unsigned k = 0; k < n; k++) {
        unsigned idx = (s_trace_i - n + k) % SPU_TRACE_N;
        fprintf(stderr, "   0x%05X -> 0x%05X\n", s_trace[idx].from, s_trace[idx].to);
    }
}

uint32_t spu_interp_run(spu_context* ctx, uint32_t start_lsa) {
    return spu_interp_run_until(ctx, start_lsa, 0);
}

/* SPU_INTERP_STATS=<seconds>: how much SPU code runs interpreted, by image
 * and 1 KB page of local store, and where the interpreter was entered. A job
 * module streamed in at an address nothing was lifted for runs here at a
 * fraction of the compiled speed, and from the outside that only looks like a
 * workload that is slow for no reason (late audio, slow decode). The entry
 * list tells the two causes apart: entries spread over a code body mean its
 * lift isn't dispatched at all; a few hot entries inside an otherwise lifted
 * body are function starts the lifter didn't find. Counts are unlocked. */
enum { IS_N = 64 };
static long s_is = -1;
static volatile long long s_is_tot;
static int s_is_img[IS_N]; static uint32_t s_is_page[IS_N]; static volatile long long s_is_cnt[IS_N];
static int s_ie_img[IS_N]; static uint32_t s_ie_pc[IS_N]; static volatile long long s_ie_cnt[IS_N];
static unsigned long long s_is_t0;

static int interp_stats_on(void)
{
    if (s_is < 0) { const char* e = getenv("SPU_INTERP_STATS"); s_is = e ? atol(e) : 0; }
    return s_is > 0;
}

static void interp_stats_bump(int* img, uint32_t* key, volatile long long* cnt, int image, uint32_t k)
{
    int i;
    for (i = 0; i < IS_N && cnt[i]; i++)
        if (img[i] == image && key[i] == k) break;
    if (i < IS_N) {
        if (!cnt[i]) { img[i] = image; key[i] = k; }
        cnt[i]++;
    }
}

static void interp_stats_top(const char* what, int* img, uint32_t* key, volatile long long* cnt, int n)
{
    fprintf(stderr, "  top %s:\n", what);
    for (int r = 0; r < n; r++) {
        int best = -1;
        for (int j = 0; j < IS_N; j++)
            if (cnt[j] > 0 && (best < 0 || cnt[j] > cnt[best])) best = j;
        if (best < 0) break;
        fprintf(stderr, "    img=0x%08X ls=0x%05X  %lld\n", (uint32_t)img[best], key[best], cnt[best]);
        cnt[best] = -cnt[best];
    }
    for (int j = 0; j < IS_N; j++) cnt[j] = 0;
}

static void interp_stats_step(const spu_context* ctx)
{
    interp_stats_bump(s_is_img, s_is_page, s_is_cnt, ctx->image_id, ctx->pc & ~0x3FFu);
    if ((++s_is_tot & 0xFFFF) != 0) return;
    struct timespec ts; timespec_get(&ts, TIME_UTC);   /* stdlib: fixtures link this file alone */
    unsigned long long now = (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
    if (!s_is_t0) { s_is_t0 = now; return; }
    if (now - s_is_t0 < (unsigned long long)s_is * 1000ull) return;
    fprintf(stderr, "[spu-interp] %.1fM steps/s over %lds\n", s_is_tot / 1e6 / (double)s_is, s_is);
    interp_stats_top("pages (steps)", s_is_img, s_is_page, s_is_cnt, 6);
    interp_stats_top("entries (calls)", s_ie_img, s_ie_pc, s_ie_cnt, 8);
    s_is_tot = 0; s_is_t0 = now;
}

/* SPU_INTERP_ENTRIES=<file>: every distinct place the interpreter is entered,
 * keyed by (image, the job module resident in the code buffer at LS 0x4000,
 * entry LSA), with counts; rewritten every 20 s. Feeds the jobmod lifter's
 * extra function seeds (code reached only through function pointers). */
enum { IE_N = 8192 };
static struct { volatile uint64_t key; volatile long long n; } s_ie_tab[IE_N];
static void interp_entries_note_k(const spu_context* ctx, uint32_t pc, int step);
static void interp_entries_note(const spu_context* ctx, uint32_t pc) { interp_entries_note_k(ctx, pc, 0); }
static void interp_entries_note_k(const spu_context* ctx, uint32_t pc, int step)
{
    static int on = -1; static char path[400];
    if (on < 0) { const char* e = getenv("SPU_INTERP_ENTRIES"); on = e && *e; if (on) snprintf(path, sizeof path, "%s", e); }
    if (!on) return;
    /* Entries: keyed by the module in the code buffer at 0x4000 (the seed
     * tool's view). Step samples: by the resident region covering pc, so
     * non-jobmod code (tasks, plugins) is named too; "own" marks a covering slot. */
    int res = 0, own = 0;
    const uint32_t pcm = pc & 0x3FFFC;
    for (unsigned s = 0; s < 4; ++s) {
        const int im = ctx->resident_code[s].image_id;
        if (!im) continue;
        if (step && pcm >= ctx->resident_code[s].lsa && pcm - ctx->resident_code[s].lsa < ctx->resident_code[s].size) { res = im; own = 1; }
        else if (!own && ctx->resident_code[s].lsa == 0x4000) res = im;
    }
    /* SPU_DUMP_LS_STEP=<page>:<path>: dump LS + slots once, at the first
     * sampled interpreted step in that 256-byte page that no slot owns. */
    if (step && !own) {
        /* <page>[,<page>...]:<path> (up to 8 pages): with several pages each
         * dump goes to <path>_<page>.bin. */
        static int s_np = -1; static long s_pgs[8]; static char s_base[400]; static volatile int s_dn[8];
        if (s_np < 0) { const char* e = getenv("SPU_DUMP_LS_STEP"); int n = 0;
            if (e) { char* c = (char*)e;
                     while (n < 8) { s_pgs[n++] = strtol(c, &c, 0); if (*c != ',') break; c++; }
                     if (*c == ':') snprintf(s_base, sizeof s_base, "%s", c + 1); else n = 0; }
            s_np = n; }
        int k = -1;
        for (int i = 0; i < s_np; i++) if ((pcm & 0x3FF00) == (uint32_t)s_pgs[i]) k = i;
        char s_p[440];
        if (k >= 0) {
            if (s_np == 1) snprintf(s_p, sizeof s_p, "%s", s_base);
            else snprintf(s_p, sizeof s_p, "%s_%05lX.bin", s_base, s_pgs[k]);
        }
        if (k >= 0 && !__atomic_exchange_n(&s_dn[k], 1, __ATOMIC_SEQ_CST)) {
            FILE* f = fopen(s_p, "wb");
            if (f) { fwrite(ctx->ls, 1, 0x40000, f); fclose(f); }
            char rp[420]; snprintf(rp, sizeof rp, "%s.regs", s_p);
            if ((f = fopen(rp, "w"))) {
                fprintf(f, "spu_id=0x%X image=%d ovl=%d task=%d pc=0x%05X\n", ctx->spu_id, ctx->image_id, ctx->resident_ovl, ctx->resident_task, pcm);
                for (unsigned s2 = 0; s2 < 4; ++s2)
                    fprintf(f, "resident[%u] img=%d lsa=0x%X size=0x%X ea=0x%08X vs=%d\n", s2, ctx->resident_code[s2].image_id,
                            ctx->resident_code[s2].lsa, ctx->resident_code[s2].size, ctx->resident_code[s2].source_ea, ctx->resident_code[s2].verify_state);
                for (int r = 0; r < 128; r++)
                    fprintf(f, "r%d %08X %08X %08X %08X\n", r, ctx->gpr[r]._u32[0], ctx->gpr[r]._u32[1], ctx->gpr[r]._u32[2], ctx->gpr[r]._u32[3]);
                fclose(f);
            }
        }
    }
    const uint64_t key = ((uint64_t)(uint32_t)(ctx->image_id & 0x3FF) << 52) | ((uint64_t)(uint32_t)(ctx->resident_task & 0x3FF) << 42) |
                         ((uint64_t)own << 41) | ((uint64_t)(uint32_t)res << 20) |
                         (step ? (pc & 0x3FF00) : (pc & 0x3FFFC)) | (uint64_t)(step ? 1 : 0) << 62 | 1ull << 63;
    uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 51) & (IE_N - 1);
    for (unsigned i = 0; i < 64; i++, h = (h + 1) & (IE_N - 1)) {
        uint64_t k = s_ie_tab[h].key;
        if (k == key) { __atomic_fetch_add(&s_ie_tab[h].n, 1, __ATOMIC_RELAXED); break; }
        if (!k) {
            uint64_t z = 0;
            if (__atomic_compare_exchange_n(&s_ie_tab[h].key, &z, key, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                __atomic_fetch_add(&s_ie_tab[h].n, 1, __ATOMIC_RELAXED); break; }
            if (z == key) { __atomic_fetch_add(&s_ie_tab[h].n, 1, __ATOMIC_RELAXED); break; }
        }
    }
    static volatile unsigned long long last; static volatile int writing;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long long now = (unsigned long long)ts.tv_sec;
    if (!last) last = now;
    if (now - last >= 20 && !__atomic_exchange_n(&writing, 1, __ATOMIC_ACQUIRE)) {
        last = now;
        char tmp[420]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
        FILE* f = fopen(tmp, "w");
        if (f) {
            for (unsigned i = 0; i < IE_N; i++) if (s_ie_tab[i].key) {
                uint64_t k = s_ie_tab[i].key;
                fprintf(f, "%s img=%d res=%d lsa=0x%05X n=%lld task=%d own=%d\n", (k >> 62) & 1 ? "steps" : "entry", (int)((k >> 52) & 0x3FF),
                        (int)((k >> 20) & 0xFFFFF), (unsigned)(k & 0x3FFFC), s_ie_tab[i].n, (int)((k >> 42) & 0x3FF), (int)((k >> 41) & 1));
            }
            fclose(f); rename(tmp, path);
        }
        __atomic_store_n(&writing, 0, __ATOMIC_RELEASE);
    }
}

uint32_t spu_interp_run_until(spu_context* ctx, uint32_t start_lsa, uint32_t stop_lsa) {
    interp_entries_note(ctx, start_lsa);
    /* SPU_DUMP_LS_AT=<lsa>:<path>: write this SPU's whole local store (and a
     * register file next to it, <path>.regs) the first time the interpreter is
     * entered at <lsa> -- to capture code bodies that run interpreted so they
     * can be lifted. */
    { static long s_at = -2; static char s_path[400]; static volatile int s_done;
      if (s_at == -2) { const char* e = getenv("SPU_DUMP_LS_AT"); s_at = -1;
          if (e) { char* c; s_at = strtol(e, &c, 0); if (*c == ':') snprintf(s_path, sizeof s_path, "%s", c + 1); else s_at = -1; } }
      if (s_at >= 0 && (start_lsa & 0x3FFFC) == (uint32_t)s_at && !__atomic_exchange_n(&s_done, 1, __ATOMIC_SEQ_CST)) {
          FILE* f = fopen(s_path, "wb");
          if (f) { fwrite(ctx->ls, 1, 0x40000, f); fclose(f); }
          char rp[420]; snprintf(rp, sizeof rp, "%s.regs", s_path);
          if ((f = fopen(rp, "w"))) {
              fprintf(f, "spu_id=0x%X image=%d ovl=%d task=%d pc=0x%05X\n", ctx->spu_id, ctx->image_id, ctx->resident_ovl, ctx->resident_task, start_lsa);
              for (unsigned s2 = 0; s2 < 4; ++s2)
                  fprintf(f, "resident[%u] img=%d lsa=0x%X size=0x%X ea=0x%08X\n", s2, ctx->resident_code[s2].image_id,
                          ctx->resident_code[s2].lsa, ctx->resident_code[s2].size, ctx->resident_code[s2].source_ea);
              for (int r = 0; r < 128; r++)
                  fprintf(f, "r%d %08X %08X %08X %08X\n", r, ctx->gpr[r]._u32[0], ctx->gpr[r]._u32[1], ctx->gpr[r]._u32[2], ctx->gpr[r]._u32[3]);
              fclose(f);
          }
          fprintf(stderr, "[spu-dump-ls] spu=0x%X img=%d entry=0x%05X -> %s\n", ctx->spu_id, ctx->image_id, start_lsa, s_path);
#if (defined(__linux__) || defined(PS3_MINGW))
          { extern int backtrace(void**, int); extern void backtrace_symbols_fd(void* const*, int, int);
            void* bt[24]; int nb = backtrace(bt, 24); backtrace_symbols_fd(bt, nb, 2); }
#endif
      } }
    if (interp_stats_on()) {
        /* Credit an entry inside a resident code region to the image that
         * owns it, so the list names the lift that's missing the entry. */
        uint32_t pc = start_lsa & 0x3FFFC; int owner = ctx->image_id;
        for (unsigned s = 0; s < 4; ++s)
            if (ctx->resident_code[s].image_id && pc >= ctx->resident_code[s].lsa &&
                pc - ctx->resident_code[s].lsa < ctx->resident_code[s].size)
                owner = ctx->resident_code[s].image_id;
        interp_stats_bump(s_ie_img, s_ie_pc, s_ie_cnt, owner, pc);
    }
    ctx->pc = start_lsa & 0x3FFFC;
    ctx->status = SPU_STATUS_RUNNING;
    uint64_t steps = 0;
    /* YDKJ_SPU_TRACE=N: log the last N PCs into a ring buffer and dump them when the
     * interp halts -- shows the path to a branch-to-0 (the cri task/policy wall). */
    static int _tr=-1; if(_tr<0){const char*e=getenv("YDKJ_SPU_TRACE");_tr=e?atoi(e):0;}
    static uint64_t _cap=0; { static int _ci=0; if(!_ci){_ci=1; const char*e=getenv("SPU_STEPCAP"); _cap=e?strtoull(e,0,0):0;} }
    /* YDKJ_CRI_GATE1TRACE=N: cri decode task busy-spins in the validator func_00026E80
     * (LS 0x26E80..0x26F14), a straight-line leaf that returns r3 = 0 / 0x8041090F /
     * 0x80410909. Hand-decoding its selb/fsm/gb/ceqh lanes proved unreliable, so log the
     * ACTUAL runtime result + inputs the first N times it returns. Fires on range-exit
     * (pc left the fn), when r3 and the leaf's non-restored intermediates are still live. */
    static int _g1=-1; if(_g1<0){const char*e=getenv("YDKJ_CRI_GATE1TRACE");_g1=e?atoi(e):0;}
    static int _g1in=0;
    uint32_t ring[64]; int rc=0, rn=0;
    for (;;) {
        /* Match the lifted path: only synthetic HLE tasks may bypass the
         * resident policy. Real tasksets also store 0xA70 in their API table.
         * Preserve the legacy CRI return convention while invoking the HLE. */
        if (ctx->pc == 0xA70u) {
            uint32_t sc = ((uint32_t)ctx->ls[0x27C4]<<24)|((uint32_t)ctx->ls[0x27C5]<<16)
                        | ((uint32_t)ctx->ls[0x27C6]<<8) | ctx->ls[0x27C7];
            /* Same rule as the lifted path: with nothing at 0xA70 (word 0) no real
             * policy is resident, so only the HLE can serve the task syscall. */
            const int a70_empty = !ctx->ls[0xA70] && !ctx->ls[0xA71] && !ctx->ls[0xA72] && !ctx->ls[0xA73];
            { static volatile int s_dn = 0; static int s_dbg = -1;
              if (s_dbg < 0) s_dbg = getenv("SPU_A70_DEBUG") ? 1 : 0;
              if (s_dbg && (a70_empty || ctx->spu_id == 0x2005) && s_dn++ < 12)
                  fprintf(stderr, "[a70-interp] spu=0x%X w=%02X%02X%02X%02X img=%d policy=%d sc=0x%X taskset@27BC=%02X%02X%02X%02X lr=0x%05X\n",
                          ctx->spu_id, ctx->ls[0xA70], ctx->ls[0xA71], ctx->ls[0xA72], ctx->ls[0xA73], ctx->image_id, ctx->policy_mode, sc, ctx->ls[0x27BC], ctx->ls[0x27BD],
                          ctx->ls[0x27BE], ctx->ls[0x27BF], ctx->gpr[0]._u32[0] & SPU_LS_MASK); }
            if (ctx->image_id == 22 || (ctx->policy_mode && sc == 0xA70u) ||
                (!ctx->policy_mode && sc == 0xA70u && (a70_empty || spu_taskset_force_hle(ctx)))) {
                extern void spu_spurs_taskset_syscall(spu_context*);
                int _save = ctx->image_id; ctx->image_id = 22;
                spu_spurs_taskset_syscall(ctx);
                ctx->image_id = _save;
                ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;   /* resume at link r0 */
                continue;
            }
        }
        /* Rejoin the compiled fast path only for images that HAVE lifted
         * functions (image_id >= 0). image_id < 0 = pure interpretation: an
         * un-lifted image (e.g. a title's raw SPU jobs) must never rejoin
         * another image's functions that happen to share an LS address. */
        /* ponytail: pc-only match; a recursive call through the same site would stop early -- compare r1 too if one shows up. */
        if (ctx->image_id >= 0) { extern void spu_interp_track_task(spu_context*); spu_interp_track_task(ctx); }
        if (ctx->image_id >= 0 && ((stop_lsa && ctx->pc == stop_lsa) || spu_lifted_lookup(ctx, ctx->pc))) { g_spu_interp_steps = steps; g_spu_interp_last_pc = ctx->pc; return ctx->pc; }  /* rejoin fast path */
        g_spu_interp_last_pc = ctx->pc;
        /* Asynchronous SPU interrupts in interpreted code (MotorStorm port). The lifted
         * dispatcher takes a pending interrupt after every transfer while int_enable is set;
         * the interpreter never checked, so a bie/bid window (the Wws job-manager PM spins in
         * one at LS 0x2D00 waiting for its DMA-list stall-and-notify interrupt) could never
         * fire. SPU_INTERP_NOIRQ=1 restores the old behaviour. */
        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) {
            static int s_ni = -1; if (s_ni < 0) s_ni = getenv("SPU_INTERP_NOIRQ") ? 1 : 0;
            if (!s_ni) {
                extern void (*spu_take_interrupt(spu_context*, void (*)(spu_context*)))(spu_context*);
                static volatile long s_tk = 0;
                const uint32_t at = ctx->pc;
                spu_take_interrupt(ctx, 0);
                if (!ctx->int_enable && s_tk++ < 20)
                    fprintf(stderr, "[spu-interp] interrupt taken at LS 0x%05X -> 0x%05X\n", at, ctx->pc & SPU_LS_MASK);
                if (!ctx->int_enable) continue;   /* taken: run the handler from ctx->pc */
            }
        }
        /* SPU_INTERP_PCTRACE=<lo>-<hi>[,<file>]: log every interpreted block entry (pc not the
         * fall-through of the previous instruction) inside [lo,hi) with a few registers, to
         * <file> (default spu_pctrace.txt), at most SPU_INTERP_PCTRACE_MAX lines (default 400000).
         * MotorStorm port: follow the Wws job-manager PM (PS3_PM_NOLIFT=wwsjob). */
        { static int s_pt = -1; static uint32_t s_lo, s_hi; static FILE* s_pf; static long long s_left;
          static SPU_THREAD_LOCAL uint32_t t_prev = 0xFFFFFFFFu;
          if (s_pt < 0) {
              const char* e = getenv("SPU_INTERP_PCTRACE"); s_pt = 0;
              if (e) { char* d; s_lo = (uint32_t)strtoul(e, &d, 16); if (*d == '-') s_hi = (uint32_t)strtoul(d + 1, &d, 16);
                       const char* fn = (*d == ',') ? d + 1 : "spu_pctrace.txt"; s_pf = fopen(fn, "w");
                       const char* m = getenv("SPU_INTERP_PCTRACE_MAX"); s_left = m ? atoll(m) : 400000; s_pt = s_pf ? 1 : 0; } }
          if (s_pt && s_left > 0 && ctx->pc >= s_lo && ctx->pc < s_hi && ctx->pc != t_prev + 4) {
              s_left--;
              fprintf(s_pf, "%05X spu=%X r3=%08X r4=%08X r5=%08X r6=%08X lr=%05X\n", ctx->pc, ctx->spu_id,
                      ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0],
                      ctx->gpr[0]._u32[0] & SPU_LS_MASK);
              if ((s_left & 1023) == 0) fflush(s_pf);
          }
          t_prev = ctx->pc; }
        if (_g1>0) {
            int inr = (ctx->pc >= 0x26E80u && ctx->pc < 0x26F14u);
            if (inr) { _g1in = 1; }
            else if (_g1in) {
                _g1in = 0;
                #define GLB(o) (((uint32_t)ctx->ls[(o)]<<24)|((uint32_t)ctx->ls[(o)+1]<<16)|((uint32_t)ctx->ls[(o)+2]<<8)|ctx->ls[(o)+3])
                fprintf(stderr,"[gate1] func_00026E80 ret r3=%08X | LS2FB0=%08X LS2FB4=%08X LS2FB8=%08X | LS1E0=%08X LS1E4=%08X LS1E8=%08X | r1=%05X r29=%08X r32=%08X r16=%08X r22=%08X r8=%08X r6=%08X\n",
                    ctx->gpr[3]._u32[0], GLB(0x2FB0),GLB(0x2FB4),GLB(0x2FB8), GLB(0x1E0),GLB(0x1E4),GLB(0x1E8),
                    ctx->gpr[1]._u32[0], ctx->gpr[29]._u32[0], ctx->gpr[32]._u32[0],
                    ctx->gpr[16]._u32[0], ctx->gpr[22]._u32[0], ctx->gpr[8]._u32[0], ctx->gpr[6]._u32[0]);
                #undef GLB
                fflush(stderr); _g1--;
            }
        }
        if (_tr>0) { ring[rc&63]=ctx->pc; rc++; if(rn<64)rn++; }
        steps++;
        if (!(steps & 255)) interp_entries_note_k(ctx, ctx->pc, 1);
        if (interp_stats_on()) interp_stats_step(ctx);
        /* SPU_STEPCAP=N: a task that never halts (infinite work/wait loop) never
         * dumps its ring. Force a one-shot dump after N steps to see where it loops. */
        if (_tr>0 && _cap && steps == _cap) {
            fprintf(stderr,"[spu-trace] STEPCAP pc=0x%05X after %llu steps; last %d PCs:",
                    ctx->pc, (unsigned long long)steps, rn);
            for(int k=rn;k>0;k--) fprintf(stderr," %05X", ring[(rc-k)&63]);
            fprintf(stderr,"\n");
            /* dump the LS 0x2700 SpursTasksetContext the poll reads -- compare to the
             * working RPCS3 SPU0 dump (RUNNING/READY/ENABLED=0x80000000, SIGNALLED=0). */
            #define LB(o) (((uint32_t)ctx->ls[(o)]<<24)|((uint32_t)ctx->ls[(o)+1]<<16)|((uint32_t)ctx->ls[(o)+2]<<8)|ctx->ls[(o)+3])
            fprintf(stderr,"[spu-trace] LS ctx: RUN=%08X READY=%08X PEND=%08X ENA=%08X SIG=%08X WAIT=%08X | 2790=%08X 2794=%08X 27D8=%08X 2FB0=%08X\n",
                LB(0x2700),LB(0x2710),LB(0x2720),LB(0x2730),LB(0x2740),LB(0x2750),LB(0x2790),LB(0x2794),LB(0x27D8),LB(0x2FB0));
            #undef LB
            fflush(stderr); _tr--; g_spu_interp_steps=steps; return 0x2000u;
        }
        if (spu_step(ctx)) {
            /* stop 0x110 = SYS_SPU_THREAD_STOP_RECEIVE_EVENT. The worker writes
             * the SPU queue number to its out-mailbox, stops, and lv2 replies
             * with {CELL_OK, data1, data2, data3} in the in-mailbox -- which is
             * how these sim SPUs receive each frame's work-descriptor EA.
             * Treating the stop as "job finished" let them resume with nothing
             * in that structure and DMA their results to address 0.
             * Service it and keep running; with no event pending, fall through
             * to the old behaviour so nothing waits forever. */
            if (ctx->stop_code == 0x110 && g_spu_pending_evt_valid) {
                spu_channel_read(&ctx->ch_out_mbox);      /* the SPU queue key */
                ctx->rcv_evt[0] = 0;                      /* CELL_OK */
                ctx->rcv_evt[1] = g_spu_pending_evt[0];
                ctx->rcv_evt[2] = g_spu_pending_evt[1];
                ctx->rcv_evt[3] = g_spu_pending_evt[2];
                ctx->rcv_evt_n = 4; ctx->rcv_evt_i = 0;
                g_spu_pending_evt_valid = 0;
                ctx->status = SPU_STATUS_RUNNING;
                continue;
            }
            g_spu_interp_steps = steps;
            if (_tr>0) { fprintf(stderr,"[spu-trace] halt stop=0x%X pc=0x%05X after %llu steps; last %d PCs:",
                    ctx->stop_code, ctx->pc, (unsigned long long)steps, rn);
                for(int k=rn;k>0;k--) fprintf(stderr," %05X", ring[(rc-k)&63]);
                fprintf(stderr,"\n"); fflush(stderr); _tr--; }
            return ctx->stop_code; }
    }
}

void spu_dispatch(spu_context* ctx, uint32_t target) {
    for (;;) {
        target &= 0x3FFFC;
        spu_lifted_fn fn = spu_lifted_lookup(ctx, target);
        if (fn) { ctx->pc = target; fn(ctx); return; }
        uint32_t next = spu_interp_run(ctx, target);
        if (ctx->status & (SPU_STATUS_STOPPED_BY_STOP | SPU_STATUS_STOPPED_BY_HALT))
            return;
        if ((next & 0x3FFFC) == target) return;   /* no-progress guard */
        target = next;
    }
}
