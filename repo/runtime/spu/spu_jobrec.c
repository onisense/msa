/* Record a WWS job as the game runs it, and run it again on its own.
 *
 * PS3_JOBREC=<go file>:<image>@<LS address>:<jobs>:<folder>   once <go file> exists, the next <jobs> runs of the
 *     function at that address (hex) of the job module <image> are written to <folder>/NNN.job: the SPU's state on entry and on return,
 *     and everything that came in from outside (what each MFC command changed, channel reads).
 *     Several kinds of job at once: <image>@<LS address>+<image>@<LS address>..., <jobs> of each, to <folder>/<image>-NNN.job.
 * PS3_JOBREPLAY=<rounds>:<file>[:<file>...]      instead of the game: run those jobs <rounds> times,
 *     print the time of each, and say whether every transfer (its parameters and, for a PUT, its
 *     data) and the state on return match the recording.
 * The same input every time makes a change of a few percent visible, which a race does not. */
#include "spu_context.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>

int g_ps3_jr = -1;                    /* -1 not looked at yet, 0 off, 1 waiting or recording, 2 replaying */
extern SPU_THREAD_LOCAL void (*g_spu_trampoline_fn)(spu_context*);

typedef struct { uint32_t kind, a[12]; uint32_t blocks; } jr_event;     /* then <blocks> of jr_block */
typedef struct { uint32_t at; uint8_t b[16]; } jr_block;
typedef struct { uint32_t back, sp; int say; uint32_t kind; spu_context* in; uint8_t* before; uint8_t* ev; size_t n, cap; double t0; uint32_t cmds; } jr_rec;
#define JR_MAX (48u << 20)
static SPU_THREAD_LOCAL jr_rec* t_rec;
static char s_go[512], s_dir[512]; static uint32_t s_jobs, s_kinds; static struct { uint32_t image, pc, taken; } s_kind[8]; static int s_armed;

static char s_hz_go[512]; static uint32_t s_hz_image, s_hz_frames, s_hz_ms;      /* PS3_JOBHAZ */
static double jr_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec * 1e-6; }
static uint32_t jr_hash(const uint8_t* p, uint32_t n)
{
    uint32_t h = 2166136261u; while (n--) h = (h ^ *p++) * 16777619u; return h;
}
static void jr_init(void)
{
    static int once; if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) return;
    const char* e = getenv("PS3_JOBREC");
    char kinds[256];
    if (e && sscanf(e, "%511[^:]:%255[^:]:%u:%511s", s_go, kinds, &s_jobs, s_dir) == 4)
        for (char* k = strtok(kinds, "+"); k && s_kinds < 8; k = strtok(0, "+"))
            if (sscanf(k, "%u@%x", &s_kind[s_kinds].image, &s_kind[s_kinds].pc) == 2) s_kinds++;
    e = getenv("PS3_JOBHAZ");
    if (e && sscanf(e, "%511[^:]:%u:%u:%u", s_hz_go, &s_hz_image, &s_hz_frames, &s_hz_ms) != 4) s_hz_image = 0;
    g_ps3_jr = s_kinds != 0 || s_hz_image;
}
static void jr_put(jr_rec* r, const void* p, size_t n)
{
    if (r->n + n > r->cap) { r->cap = (r->n + n) * 2 + 65536; r->ev = realloc(r->ev, r->cap); }
    memcpy(r->ev + r->n, p, n); r->n += n;
}
/* PUTs to compare: plain and list-free, and the conditional store of a lock line. */
static uint32_t jr_out(const spu_context* c, uint32_t cmd)
{
    const uint32_t op = cmd & 0xFFu, lsa = c->mfc_lsa & SPU_LS_MASK;
    uint32_t n = (op >= 0x20 && op < 0x24) ? c->mfc_size : (op == 0xB4 || op == 0xB0 || op == 0xB8) ? 128u : 0;
    if (lsa + n > SPU_LS_SIZE) n = 0;
    return n ? jr_hash(c->ls + lsa, n) : 0;
}
static jr_event jr_cmd(const spu_context* c, uint32_t cmd)
{
    jr_event e = { 'C', { cmd, c->mfc_lsa, c->mfc_eah, c->mfc_eal, c->mfc_size, c->mfc_tag, 0, jr_out(c, cmd) }, 0 };
    return e;
}

/* ---- recording ----
 * A job need not come back to the host frame it was called from (its return can go through
 * spu_restart_dispatch, which drops every frame), so the recording holds no frame either: it begins
 * when the job is entered and ends when the SPU is back at the return address with the same stack. */
static uint32_t s_back, s_sp;                      /* replay: the same two */
static double s_done, s_start;
extern void spu_halt(spu_context*);
static void jr_drop(jr_rec* r) { t_rec = 0; free(r->in); free(r->before); free(r->ev); free(r); }

/* PS3_JOBHAZ=<go file>:<image>:<frames>:<ms>   what the jobs of module <image> read in a frame, and how long after they are all
 * done (spu_jobhaz_frame, from the game's own wait for them) somebody writes something else there: how far the next
 * frame could run ahead of them. Looked at over and over for <ms>. */
#include <pthread.h>
typedef struct { uint32_t ea, size; } hz_range;
#define HZ_MAX (1u << 20)
static hz_range* s_hz; static uint32_t s_hz_n; static int s_hz_on;
static SPU_THREAD_LOCAL int t_hz;
extern uint8_t* vm_base;
static void hz_add(uint32_t ea, uint32_t size)
{
    if (!size) return;
    const uint32_t i = __atomic_fetch_add(&s_hz_n, 1u, __ATOMIC_RELAXED);
    if (i < HZ_MAX) { s_hz[i].ea = ea; s_hz[i].size = size; }
}
static void hz_cmd(spu_context* ctx, uint32_t cmd)
{
    const uint32_t op = cmd & 0xFFu;
    if (op >= 0x40 && op < 0x44) hz_add(ctx->mfc_eal, ctx->mfc_size);
    else if (op == 0xD0) hz_add(ctx->mfc_eal & ~127u, 128u);
    else if (op >= 0x44 && op < 0x48)
        for (uint32_t o = 0; o + 8u <= ctx->mfc_size; o += 8u) {
            const uint8_t* l = ctx->ls + ((ctx->mfc_eal + o) & SPU_LS_MASK & ~7u);
            hz_add((uint32_t)l[4] << 24 | l[5] << 16 | l[6] << 8 | l[7], ((uint32_t)l[2] << 8 | l[3]) & 0x7FFFu);
        }
}
static int hz_cmp(const void* a, const void* b)
{
    const hz_range* x = a, *y = b; return x->ea != y->ea ? (x->ea < y->ea ? -1 : 1) : x->size != y->size ? (x->size < y->size ? -1 : 1) : 0;
}
typedef struct { hz_range* r; uint32_t n; double t0; uint8_t* was; } hz_work;
static void* hz_thread(void* p)
{
    hz_work* w = p; uint32_t n = 0, rounds = 0; size_t o;
    float* when = calloc(w->n + 1u, sizeof *when); const double t1 = jr_now();
    while (jr_now() - w->t0 < s_hz_ms) {
        o = 0; rounds++;
        for (uint32_t i = 0; i < w->n; i++) {
            if (!when[i] && memcmp(w->was + o, vm_base + w->r[i].ea, w->r[i].size)) when[i] = (float)(jr_now() - w->t0);
            o += w->r[i].size;
        }
    }
    /* Each stretch once: the time of its change goes along in the sort. */
    typedef struct { hz_range r; float when; const uint8_t* was; } hz_one; hz_one* v = malloc((w->n + 1u) * sizeof *v);
    o = 0; for (uint32_t i = 0; i < w->n; i++) { v[i].r = w->r[i]; v[i].when = when[i]; v[i].was = w->was + o; o += w->r[i].size; }
    qsort(v, w->n, sizeof *v, hz_cmp);
    for (uint32_t i = 0; i < w->n; i++) if (!n || hz_cmp(&v[i].r, &w->r[n - 1])) { w->r[n] = v[i].r; when[n] = v[i].when; v[n] = v[i]; n++; }
    fprintf(stderr, "[jobhaz] %u reads, %u different; first look %.2f ms after the end, %u looks\n", w->n, n, t1 - w->t0, rounds);
    for (uint32_t i = 0; i < n;) {                    /* by 64 KB */
        uint32_t j = i, c = 0, soon = 0; float a = 1e9f, b = 0;
        for (; j < n && w->r[j].ea >> 16 == w->r[i].ea >> 16; j++) if (when[j]) { c++; soon += when[j] < 9.0f; if (when[j] < a) a = when[j]; if (when[j] > b) b = when[j]; }
        if (c) { uint32_t k = i; while (when[k] != a) k++; fprintf(stderr, "[jobhaz]   %08X: %u read, %u changed, %u of them within 9 ms, first %.2f ms (%08X, %u bytes), last %.2f ms\n",
                         w->r[i].ea & ~0xFFFFu, j - i, c, soon, a, w->r[k].ea, w->r[k].size, b);
            for (k = i; k < j && soon; k++) if (when[k] && when[k] < 9.0f && w->r[k].size <= 128u) {
                char t[800]; int at = 0; for (uint32_t q = 0; q < w->r[k].size; q += 4u) if (memcmp(v[k].was + q, vm_base + w->r[k].ea + q, 4)) at += snprintf(t + at, sizeof t - (size_t)at, " +%X %08X>%08X", q, __builtin_bswap32(*(uint32_t*)(v[k].was + q)), __builtin_bswap32(*(uint32_t*)(vm_base + w->r[k].ea + q)));
                fprintf(stderr, "[jobhaz]     %08X%s\n", w->r[k].ea, t);
            } }
        i = j;
    }
    free(v); free(w->was); free(when); free(w->r); free(w);
    __atomic_store_n(&s_hz_on, 1, __ATOMIC_RELEASE);
    return 0;
}
/* Something the job scheduler reads for the jobs before they start. */
void spu_jobhaz_add(uint32_t ea, uint32_t size) { if (s_hz_image && __atomic_load_n(&s_hz_on, __ATOMIC_ACQUIRE) == 2) for (; size; ea += 16u, size -= 16u) hz_add(ea, 16u); }
/* From the thread that has just seen all jobs of the frame finish. */
void spu_jobhaz_frame(void)
{
    if (!s_hz_image) return;
    const int on = __atomic_load_n(&s_hz_on, __ATOMIC_ACQUIRE);
    if (!on) { if (access(s_hz_go, F_OK)) return; s_hz = malloc(HZ_MAX * sizeof *s_hz); s_hz_n = 0; __atomic_store_n(&s_hz_on, 1, __ATOMIC_RELEASE); return; }
    if (on == 1) { __atomic_store_n(&s_hz_n, 0, __ATOMIC_RELAXED); __atomic_store_n(&s_hz_on, 2, __ATOMIC_RELEASE); return; }   /* the next frame from its start */
    if (on != 2 || !s_hz_frames) return;
    s_hz_frames--;
    hz_work* w = malloc(sizeof *w); w->n = s_hz_n < HZ_MAX ? s_hz_n : HZ_MAX; w->t0 = jr_now();
    w->r = s_hz; s_hz = malloc(HZ_MAX * sizeof *s_hz); s_hz_n = 0;
    size_t all = 0, o = 0; for (uint32_t i = 0; i < w->n; i++) all += w->r[i].size;
    w->was = malloc(all + 1u);                        /* here and now: the game is held up while it is copied */
    for (uint32_t i = 0; i < w->n; i++) { memcpy(w->was + o, vm_base + w->r[i].ea, w->r[i].size); o += w->r[i].size; }
    w->t0 = jr_now();
    __atomic_store_n(&s_hz_on, 3, __ATOMIC_RELEASE);
    pthread_t t; if (!pthread_create(&t, 0, hz_thread, w)) pthread_detach(t);
}
int spu_jobrec_enter(spu_context* ctx, void (*fn)(spu_context*), uint32_t image)
{
    (void)fn;
    if (g_ps3_jr < 0) jr_init();
    t_hz = image == s_hz_image && s_hz_image;
    if (g_ps3_jr != 1 || t_rec) return 0;
    uint32_t kind = 0;
    while (kind < s_kinds && (image != s_kind[kind].image || (ctx->pc & SPU_LS_MASK) != s_kind[kind].pc)) kind++;
    if (kind == s_kinds) return 0;
    if (!s_armed) { if (access(s_go, F_OK)) return 0; s_armed = 1; }
    if (__atomic_load_n(&s_kind[kind].taken, __ATOMIC_RELAXED) >= s_jobs) return 0;     /* others may still be recording */
    jr_rec* r = calloc(1, sizeof *r); r->kind = kind;
    r->back = ctx->gpr[0]._u32[0] & SPU_LS_MASK; r->sp = ctx->gpr[1]._u32[0];
    r->in = malloc(sizeof *ctx); r->before = malloc(SPU_LS_SIZE); r->t0 = jr_now();
    memcpy(r->in, ctx, sizeof *ctx); memcpy(r->in->ls_store, ctx->ls, SPU_LS_SIZE);
    static int said; r->say = __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 12;
    if (r->say) fprintf(stderr, "[jobrec] SPU 0x%X into 0x%05X, to return to 0x%05X\n", ctx->spu_id, ctx->pc, r->back);
    t_rec = r;
    return 0;
}
/* From spu_indirect_branch and from spu_drain_call's return: is the job over? */
void spu_jobrec_left(spu_context* ctx)
{
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    if (g_ps3_jr == 2) {
        if (pc != s_back || ctx->gpr[1]._u32[0] != s_sp) return;
        s_done = jr_now(); g_spu_trampoline_fn = 0;
        spu_halt(ctx);                             /* or the driver would go on in the job manager */
        return;
    }
    jr_rec* const r = t_rec; if (!r || pc != r->back || ctx->gpr[1]._u32[0] != r->sp) return;
    if (r->say) fprintf(stderr, "[jobrec] SPU 0x%X back at 0x%05X, %u transfers, %zu bytes, %.1f ms\n", ctx->spu_id, pc, r->cmds, r->n, jr_now() - r->t0);
    const uint32_t k = r->n < 1000 ? s_jobs : __atomic_fetch_add(&s_kind[r->kind].taken, 1u, __ATOMIC_RELAXED);   /* a helper with nothing to do */
    if (k >= s_jobs) { jr_drop(r); return; }
    char path[600]; if (s_kinds > 1) snprintf(path, sizeof path, "%s/%u-%03u.job", s_dir, s_kind[r->kind].image, k);
    else snprintf(path, sizeof path, "%s/%03u.job", s_dir, k);
    FILE* f = fopen(path, "wb");
    if (f) {
        const uint64_t head[3] = { 0x324A5350u, sizeof *ctx, r->n };
        fwrite(head, sizeof head, 1, f); fwrite(r->in, sizeof *ctx, 1, f);
        fwrite(ctx->ls, SPU_LS_SIZE, 1, f); fwrite(ctx->gpr, sizeof ctx->gpr, 1, f);
        fwrite(r->ev, r->n, 1, f); fclose(f);
    }
    if (k + 1 == s_jobs) fprintf(stderr, "[jobrec] %u jobs of image %u in %s\n", s_jobs, s_kind[r->kind].image, s_dir);
    jr_drop(r);
}

/* ---- replay ---- */
static const uint8_t* s_ev; static size_t s_at, s_len; static uint32_t s_events, s_wrong;
static const jr_event* jr_next(uint32_t kind, const jr_block** b)
{
    static jr_event none;
    s_events++;
    const jr_event* e = (const jr_event*)(s_ev + s_at);
    if (s_at >= s_len || e->kind != kind) { if (!s_wrong++) printf("  event %u: expected %c\n", s_events, s_at < s_len ? e->kind : '-'); return &none; }
    s_at += sizeof *e; *b = (const jr_block*)(s_ev + s_at); s_at += e->blocks * sizeof **b;
    return e;
}

/* From spu_mfc_cmd, spu_wrch (a list-stall acknowledgement, which lets the list go on: 0x1000000 | tag), spu_rdch and
 * spu_rchcnt, before and after the real thing. 1 = done here. */
int spu_jobrec_cmd(spu_context* ctx, uint32_t cmd, void (*real)(spu_context*, uint32_t))
{
    if (g_ps3_jr == 2) {
        const jr_block* b = 0; const jr_event got = jr_cmd(ctx, cmd); const jr_event* e = jr_next('C', &b);
        /* PS3_JOBREPLAY_PUTS=DIR: what the plain puts of 1 KB and more wrote, one file each, to compare two builds. */
        static const char* puts_to = (const char*)1; if (puts_to == (const char*)1) puts_to = getenv("PS3_JOBREPLAY_PUTS");
        if (puts_to && (cmd & 0xF4u) == 0x20u && ctx->mfc_size >= 1024u && (ctx->mfc_lsa & SPU_LS_MASK) + ctx->mfc_size <= SPU_LS_SIZE) {
            static uint32_t n; char path[600]; snprintf(path, sizeof path, "%s/%05u-%05X-%08X.bin", puts_to, n++, ctx->mfc_lsa & SPU_LS_MASK, ctx->mfc_eal);
            FILE* f = fopen(path, "wb"); if (f) { fwrite(ctx->ls + (ctx->mfc_lsa & SPU_LS_MASK), ctx->mfc_size, 1, f); fclose(f); }
        }
        for (unsigned i = 0; i < 8; i++) if (i != 6 && got.a[i] != e->a[i]) {
            if (!s_wrong++) printf("  event %u, transfer 0x%X LS 0x%05X EA 0x%08X %u bytes: field %u is %08X, was %08X\n",
                                   s_events, cmd, ctx->mfc_lsa, ctx->mfc_eal, ctx->mfc_size, i, got.a[i], e->a[i]);
            break;
        }
        for (uint32_t i = 0; i < e->blocks; i++) memcpy(ctx->ls + b[i].at, b[i].b, 16);
        ctx->atomic_stat = e->a[6]; ctx->event_status = e->a[8]; ctx->list_stall_stat = e->a[9]; ctx->list_stall_mask = e->a[10];
        return 1;
    }
    if (t_hz && __atomic_load_n(&s_hz_on, __ATOMIC_RELAXED) == 2) hz_cmd(ctx, cmd);
    jr_rec* const r = t_rec; if (!r) return 0;
    /* What can it change? A PUT nothing, a plain GET its own bytes, a lock line 128, a list anything. */
    const uint32_t op = cmd & 0xFFu, lsa = ctx->mfc_lsa & SPU_LS_MASK & ~15u;
    uint32_t from = 0, to = SPU_LS_SIZE;
    if ((op >= 0x20 && op < 0x40) || op == 0xB4 || op == 0xB0 || op == 0xB8) to = 0;
    else if ((op >= 0x40 && op < 0x44) || op == 0xD0) {
        from = lsa; to = lsa + (op == 0xD0 ? 128u : ((ctx->mfc_lsa & 15u) + ctx->mfc_size + 15u) & ~15u);
        if (to > SPU_LS_SIZE) { from = 0; to = SPU_LS_SIZE; }
    }
    if (to) memcpy(r->before + from, ctx->ls + from, to - from);
    jr_event e = jr_cmd(ctx, cmd);
    real(ctx, cmd);
    e.a[6] = ctx->atomic_stat; e.a[8] = ctx->event_status; e.a[9] = ctx->list_stall_stat; e.a[10] = ctx->list_stall_mask;
    const size_t at = r->n; jr_put(r, &e, sizeof e);
    for (uint32_t i = from; i < to; i += 16)
        if (memcmp(r->before + i, ctx->ls + i, 16)) { jr_block b; b.at = i; memcpy(b.b, ctx->ls + i, 16); jr_put(r, &b, sizeof b); e.blocks++; }
    memcpy(r->ev + at, &e, sizeof e);
    r->cmds++;
    if (r->n > JR_MAX) {                                   /* it does not come back, or not to where it was called from */
        static int said; if (!said++) fprintf(stderr, "[jobrec] gave up on a job after %u transfers, %.0f ms, last 0x%X LS 0x%05X EA 0x%08X %u bytes, pc 0x%05X\n",
                                              r->cmds, jr_now() - r->t0, cmd, ctx->mfc_lsa, ctx->mfc_eal, ctx->mfc_size, ctx->pc);
        jr_drop(r);
    }
    return 1;
}
int spu_jobrec_read(uint32_t ch, u128* v)          /* replay: 1 and the recorded value */
{
    if (g_ps3_jr != 2) return 0;
    const jr_block* b; const jr_event* e = jr_next('R', &b);
    if (e->a[0] != ch) { if (!s_wrong++) printf("  event %u: read of channel %u, was %u\n", s_events, ch, e->a[0]); }
    memcpy(v, &e->a[1], 16); return 1;
}
void spu_jobrec_was_read(uint32_t ch, u128 v)
{
    if (!t_rec) return;
    if (t_rec->n > JR_MAX) { fprintf(stderr, "[jobrec] gave up on a job that keeps reading channel %u\n", ch); jr_drop(t_rec); return; }
    jr_event e = { 'R', { ch }, 0 }; memcpy(&e.a[1], &v, 16); jr_put(t_rec, &e, sizeof e);
}

static uint32_t s_depth, s_steps;
static void jr_body(spu_context* ctx)
{
    ctx->host_depth = s_depth; ctx->steps = s_steps ? s_steps : 1;     /* spu_run_with_halt clears them */
    s_start = jr_now();
    g_spu_trampoline_fn = spu_indirect_branch;
    spu_drain_call(ctx, s_back);      /* ends in spu_jobrec_left */
}

/* PS3_JOBPROF=<file>: the replay's own profile, one code address (from the start of the program) a millisecond. */
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
static uintptr_t s_pcs[1 << 17]; static volatile uint32_t s_npc;
extern const char __executable_start[];
static void jr_prof(int sig, siginfo_t* si, void* u)
{
    (void)sig; (void)si;
#if defined(__x86_64__) && defined(__linux__)
    if (s_npc < sizeof s_pcs / sizeof *s_pcs) s_pcs[s_npc++] = (uintptr_t)((ucontext_t*)u)->uc_mcontext.gregs[16] - (uintptr_t)__executable_start;
#else
    (void)u;
#endif
}

/* 0: no replay asked for. Called first thing in main(). */
int spu_jobreplay(void)
{
    const char* e = getenv("PS3_JOBREPLAY"); if (!e) return 0;
    extern int spu_run_with_halt(void (*)(spu_context*), spu_context*);
    char* list = strdup(e); char* save = 0; const int rounds = atoi(strtok_r(list, ":", &save));
    spu_context* ctx = aligned_alloc(128, (sizeof *ctx + 127) & ~(size_t)127);
    double sum = 0; int bad = 0, files = 0;
    g_ps3_jr = 2;
    const char* prof = getenv("PS3_JOBPROF");
    if (prof) {
        struct sigaction a; memset(&a, 0, sizeof a); a.sa_sigaction = jr_prof; a.sa_flags = SA_SIGINFO | SA_RESTART; sigaction(SIGPROF, &a, 0);
        const struct itimerval it = { { 0, 1000 }, { 0, 1000 } }; setitimer(ITIMER_PROF, &it, 0);
    }
    for (char* p; (p = strtok_r(0, ":", &save)); files++) {
        FILE* f = fopen(p, "rb"); uint64_t head[3];
        if (!f || fread(head, sizeof head, 1, f) != 1 || head[0] != 0x324A5350u || head[1] != sizeof *ctx) { printf("%s: not a recording of this build\n", p); return 1; }
        spu_context* in = aligned_alloc(128, (sizeof *ctx + 127) & ~(size_t)127);
        uint8_t* ls = malloc(SPU_LS_SIZE); u128 gpr[128]; uint8_t* ev = malloc(head[2] + 1);
        if (fread(in, sizeof *in, 1, f) != 1 || fread(ls, SPU_LS_SIZE, 1, f) != 1 || fread(gpr, sizeof gpr, 1, f) != 1 ||
            (head[2] && fread(ev, head[2], 1, f) != 1)) { printf("%s: cut short\n", p); return 1; }
        fclose(f);
        double best = 1e9; uint32_t wrong = 0, lsdiff = 0, regs = 0;
        for (int k = 0; k < rounds; k++) {
            memcpy(ctx, in, sizeof *ctx);
            ctx->ls = ctx->ls_store; ctx->ch_wait_cv = ctx->ch_wait_lock = 0; ctx->irq_frame = 0; ctx->coh_listed = 0; ctx->stop_request = 0;
            s_ev = ev; s_len = head[2]; s_at = 0; s_events = 0; s_wrong = 0;
            s_back = ctx->gpr[0]._u32[0] & SPU_LS_MASK; s_sp = ctx->gpr[1]._u32[0]; s_done = 0;
            s_depth = ctx->host_depth; s_steps = ctx->steps;
            spu_run_with_halt(jr_body, ctx);
            const double d = s_done - s_start; if (s_done && d < best) best = d;
            wrong += s_wrong + (s_at != s_len) + !s_done;
        }
        for (uint32_t i = 0; i < SPU_LS_SIZE; i++) lsdiff += ls[i] != ctx->ls[i];
        if (lsdiff && getenv("PS3_JOBDIFF")) {                               /* where, was and is: below the stack pointer nobody reads it any more */
            printf(" sp %05X:", ctx->gpr[1]._u32[0]);
            for (uint32_t i = 0, said = 0; i < SPU_LS_SIZE && said < 24; i++) if (ls[i] != ctx->ls[i]) { printf(" %05X %02X>%02X", i, ls[i], ctx->ls[i]); said++; }
            printf("\n");
        }
        int kept = 0;                                                         /* those of whoever called it */
        for (int i = 0; i < 128; i++) regs += memcmp(&gpr[i], &ctx->gpr[i], 16) != 0;
        for (int i = 80; i < 128; i++) kept += memcmp(&gpr[i], &ctx->gpr[i], 16) != 0;
        if (kept || memcmp(&gpr[1], &ctx->gpr[1], 16)) printf("%d KEPT registers were not put back\n", kept);
        const char* name = strrchr(p, '/');
        printf("%s %7.3f ms, %5u events%s, on return %u bytes of local store and %u registers differ\n",
               name ? name + 1 : p, best, s_events, wrong ? ", NOT the same transfers" : "", lsdiff, regs);
        sum += best; bad += wrong != 0; free(in); free(ls); free(ev);
    }
    if (prof) {
        const struct itimerval off = { { 0, 0 }, { 0, 0 } }; setitimer(ITIMER_PROF, &off, 0);
        FILE* f = fopen(prof, "w"); if (f) { for (uint32_t i = 0; i < s_npc; i++) fprintf(f, "%lx\n", (unsigned long)s_pcs[i]); fclose(f); }
    }
    printf("%d jobs, %.3f ms, %d with other transfers\n", files, sum, bad);
    fflush(stdout);
    _exit(bad != 0);
}
#else
int g_ps3_jr = 0;
int spu_jobrec_enter(spu_context* c, void (*fn)(spu_context*), uint32_t i) { (void)c; (void)fn; (void)i; return 0; }
void spu_jobrec_left(spu_context* c) { (void)c; }
int spu_jobrec_cmd(spu_context* c, uint32_t cmd, void (*real)(spu_context*, uint32_t)) { (void)c; (void)cmd; (void)real; return 0; }
int spu_jobrec_read(uint32_t ch, u128* v) { (void)ch; (void)v; return 0; }
void spu_jobrec_was_read(uint32_t ch, u128 v) { (void)ch; (void)v; }
int spu_jobreplay(void) { return 0; }
void spu_jobhaz_frame(void) {}
void spu_jobhaz_add(uint32_t ea, uint32_t size) { (void)ea; (void)size; }
#endif
