/* What the screen's own thread needs to move a finished picture on (MotorStorm port; the pictures: rsx_vk_warp.inc).
 * Included by rsx_async_backend.c only.
 *
 * PS3RECOMP_FRAME_GEN=<hz>, 30..360. The commands run as they come, as without in-between frames; beside that
 *  - every draw of the scene's material pass (more than one target) gets the number of the object it belongs to:
 *    its world matrix (c256-259, places counted from the camera, c32) against the one the same mesh had in the frame
 *    before (fg_keys; among equal meshes the nearest). Parts that moved alike share a number, 0 is the world;
 *  - when the scene is scaled onto the display buffer (OP_BLIT with its edges smoothed) a copy of it is kept;
 *  - what is drawn over it from there on, the HUD, is drawn twice more, on black and on white.
 * PS3RECOMP_FRAME_GEN_WARP=0: the older way, the whole frame drawn again for every tick (rsx_between.inc). */

#define WP_MAX  4096u
#define WP_HASH 4096u
#define WP_IDS  256u
typedef struct { u64 key, loose; u32 next, lnext, used; float m[16]; } wp_draw;
static struct {
    int on, frames; double hz;                               /* frames: pictures in between, not only what FSR needs */
    wp_draw d[2][WP_MAX]; u32 head[2][WP_HASH], lhead[2][WP_HASH], n[2], cur;
    float eye[2][3], view[2][16]; int seen[2];               /* the camera of the scene; seen: there was one */
    rsx_be_warp w; float was[WP_IDS][16], at[WP_IDS][3]; u32 ids, depth;
    int hud, bad; u32 disp, layer[2];
    /* commands of the HUD held back to be run three times: from the ring, whose end waits meanwhile */
    int group; u64 from, to; u8 vs[VS_CAP]; u32 vs_bytes, last_vs_bytes;
    int stats; u64 st_t, st_frames, st_ids, st_moved, st_draws, st_lost, st_groups, st_hud, st_ns, st_bad;
} W;

static float wp_abs(float v) { return v < 0 ? -v : v; }
static void wp_frame_reset(void)
{
    const u32 c = W.cur;
    memset(W.head[c], 0xFF, sizeof W.head[c]); memset(W.lhead[c], 0xFF, sizeof W.lhead[c]);
    W.n[c] = 0; W.seen[c] = 0; W.ids = 1; W.depth = 0; W.hud = W.bad = 0; W.disp = 0; W.w.split = 0;
}
/* now^-1 * was: a point of the object in this frame -> the same point in the last. Scale included. */
static int wp_back(const float* a, const float* b, float* o)
{
    const double x = a[5] * (double)a[10] - a[6] * (double)a[9], y = a[6] * (double)a[8] - a[4] * (double)a[10], z = a[4] * (double)a[9] - a[5] * (double)a[8];
    const double det = a[0] * x + a[1] * y + a[2] * z;
    if (!(det > 1e-12 || det < -1e-12)) return 0;
    const double q = 1.0 / det;
    const double i[9] = { x * q, (a[2] * (double)a[9] - a[1] * (double)a[10]) * q, (a[1] * (double)a[6] - a[2] * (double)a[5]) * q,
                          y * q, (a[0] * (double)a[10] - a[2] * (double)a[8]) * q, (a[2] * (double)a[4] - a[0] * (double)a[6]) * q,
                          z * q, (a[1] * (double)a[8] - a[0] * (double)a[9]) * q, (a[0] * (double)a[5] - a[1] * (double)a[4]) * q };
    double m[9];
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) m[r * 3 + c] = i[r * 3] * b[c] + i[r * 3 + 1] * b[4 + c] + i[r * 3 + 2] * b[8 + c];
    for (int c = 0; c < 3; c++) {
        o[c] = (float)m[c]; o[4 + c] = (float)m[3 + c]; o[8 + c] = (float)m[6 + c];
        o[12 + c] = (float)(b[12 + c] - (a[12] * m[c] + a[13] * m[3 + c] + a[14] * m[6 + c]));
    }
    o[3] = o[7] = o[11] = 0; o[15] = 1;
    return 1;
}
/* The number of the object a draw of the scene belongs to. */
static u32 wp_object(const rec_draw* d)
{
    const u32 c = W.cur, l = c ^ 1u;
    const float *k = (const float*)A.b_vs, *m = k + 1024;
    if (!W.seen[c]) {                                /* the scene's camera, with its first draw */
        W.seen[c] = 1;
        memcpy(W.eye[c], k + 128, 12); memcpy(W.view[c], k + 48, 64);
        const float *s = k + 2048, *o = k + 2052;
        for (int r = 0; r < 4; r++) {
            const float* v = k + r * 4;
            for (int x = 0; x < 3; x++) W.w.clip[r * 4 + x] = v[x] * s[x] + v[3] * o[x];
            W.w.clip[r * 4 + 3] = v[3];
        }
        memcpy(W.w.viewport, d->vp, 16);
        float turn = 0, far = 0;
        for (int i = 0; i < 12; i++) { const float t = wp_abs(W.view[0][i] - W.view[1][i]); if (t > turn) turn = t; }
        for (int i = 0; i < 3; i++) far += wp_abs(W.eye[0][i] - W.eye[1][i]);
        W.w.still = !W.seen[l] || turn > 0.35f || far > 6.0f;
        memcpy(W.w.view, W.view[c], 64); memcpy(W.w.view_was, W.view[l], 64);
        memset(W.was[0], 0, 64); for (int i = 0; i < 4; i++) W.was[0][i * 5] = 1;
        if (!W.w.still) for (int i = 0; i < 3; i++) W.was[0][12 + i] = W.eye[c][i] - W.eye[l][i];
    }
    W.depth = d->depth;
    if (memcmp(W.w.viewport, d->vp, 16)) {
        static int said;
        if (said++ < 6) fprintf(stderr, "[warp] a second view: %.0f %.0f %.0f %.0f beside %.0f %.0f %.0f %.0f, %u targets\n", d->vp[0], d->vp[1], d->vp[2], d->vp[3],
                                W.w.viewport[0], W.w.viewport[1], W.w.viewport[2], W.w.viewport[3], d->n_targets);
        W.w.split = 1;
    }
    if (W.n[c] == WP_MAX) return 0;
    fg_draw key; fg_keys(d, &key);
    const u32 h = (u32)(key.key >> 20) & (WP_HASH - 1u);
    wp_draw* o = &W.d[c][W.n[c]];
    const u32 g = (u32)(key.loose >> 20) & (WP_HASH - 1u);
    o->key = key.key; o->loose = key.loose; o->used = 0; memcpy(o->m, m, 64);
    o->next = W.head[c][h]; o->lnext = W.lhead[c][g]; W.head[c][h] = W.lhead[c][g] = W.n[c]++;
    W.st_draws++;
    if (W.w.still) return 0;
    const float* step = &W.was[0][12];               /* a place that stands still counts this much more in the last frame */
    wp_draw* best = NULL; float be = 3.0f;           /* metres: nothing goes farther in a frame */
    /* The same arrays; else as many vertices from other ones: some meshes are written anew every frame. */
    for (u32 loose = 0; loose < 2u && !best; loose++)
        for (u32 i = loose ? W.lhead[l][g] : W.head[l][h]; i != ~0u; i = loose ? W.d[l][i].lnext : W.d[l][i].next) {
            wp_draw* q = &W.d[l][i];
            if ((loose ? q->loose != key.loose : q->key != key.key) || q->used) continue;
            float e = 0;
            for (int x = 0; x < 3; x++) e += wp_abs(q->m[12 + x] - m[12 + x] - step[x]);
            if (e >= be) continue;
            float turn = 0; for (int x = 0; x < 11; x++) turn += wp_abs(q->m[x] - m[x]);
            e += turn < 6.0f ? 0.05f * turn : 0.3f;  /* between things in one place; a wheel may have turned any way */
            if (e < be) { be = e; best = q; if (e < 4e-4f) break; }
        }
    if (!best) {                                     /* new here: goes with what moves next to it */
        u32 id = 0; float near = 1.5f;
        for (u32 i = 1; i < W.ids; i++) {
            const float e = wp_abs(W.at[i][0] - m[12]) + wp_abs(W.at[i][1] - m[13]) + wp_abs(W.at[i][2] - m[14]);
            if (e < near) { near = e; id = i; }
        }
        W.st_lost++; return id;
    }
    best->used = 1;
    if (be < 4e-3f) return 0;
    float b[16];
    float spin = 0; for (int x = 0; x < 11; x++) { const float t = wp_abs(best->m[x] - m[x]); if (t > spin) spin = t; }
    if (spin > 0.12f || !wp_back(m, best->m, b)) {   /* a wheel: it goes where its hub goes */
        memset(b, 0, sizeof b); for (int i = 0; i < 4; i++) b[i * 5] = 1;
        for (int i = 0; i < 3; i++) b[12 + i] = best->m[12 + i] - m[12 + i];
    }
    W.st_moved++;
    for (u32 i = 1; i < W.ids; i++) {                /* moves like one before it? */
        const float* q = W.was[i];
        float r = 0, t = 0;
        for (int x = 0; x < 11; x++) { const float e = wp_abs(q[x] - b[x]); if (e > r) r = e; }
        if (r > 3e-3f) continue;
        for (int x = 0; x < 3; x++) t += wp_abs(m[12] * (q[x] - b[x]) + m[13] * (q[4 + x] - b[4 + x]) + m[14] * (q[8 + x] - b[8 + x]) + q[12 + x] - b[12 + x]);
        if (t < 4e-3f) return i;
    }
    if (W.ids == WP_IDS) return 0;
    memcpy(W.was[W.ids], b, 64); memcpy(W.at[W.ids], m + 12, 12);
    return W.ids++;
}
/* A draw of the HUD on black, on white, and where it belongs. */
static void wp_draw_layers(rec_draw* d)
{
    const u32 real = s_map[W.disp];
    for (u32 k = 0; k < 2u; k++) { s_map[W.disp] = W.layer[k]; do_draw(d, NULL, 0); }
    s_map[W.disp] = real;
    W.st_hud++;
}
static void wp_flush(void)
{
    if (!W.group) return;
    W.group = 0; W.st_groups++;
    u8 end[VS_CAP]; u32 bytes = W.vs_bytes;
    memcpy(end, A.b_vs, VS_CAP);                     /* as before the group: nothing of it has run yet */
    const u32 real = s_map[W.disp];
    for (u32 pass = 0; pass < 3u; pass++) {
        if (pass) { memcpy(A.b_vs, end, VS_CAP); if (bytes) bind_vs(A.b_vs, bytes); }
        s_map[W.disp] = pass < 2u ? W.layer[pass] : real;
        for (u64 at = W.from; at != W.to; ) {
            rec_hdr* h = (rec_hdr*)(A.ring + (at & (RING_BYTES - 1u)));
            void* p = (u8*)h + 16;
            at += h->size;
            if (h->op == OP_DRAW) { do_draw(p, NULL, pass == 2u); W.st_hud += !pass; }
            else if (h->op != OP_PAD) run(h->op, p);
        }
    }
    s_map[W.disp] = real;
}
static void wp_publish(u32 surf)
{
    const int scene = W.hud && !W.bad && surf == W.disp;
    W.st_bad += !scene;
    if (W.frames) A.real->warp_publish(A.real->user, s_map[surf], scene, now_ns());
    else A.real->present(A.real->user, s_map[surf]);
    STORE(&A.presents_done, A.presents_done + 1u); gate_wake(&A.sync, 1);
    W.st_frames++; W.st_ids += W.ids - 1u;
    W.cur ^= 1u;
    wp_frame_reset();
    const u64 t = now_ns();
    if (W.stats && t - W.st_t > 5000000000ull) {
        const double n = W.st_frames ? (double)W.st_frames : 1;
        if (W.st_t) fprintf(stderr, "[warp] a frame: %.0f draws of the scene, %.0f moved, %.0f with no last place, %.0f objects, %.0f HUD draws in %.1f groups, %.2f ms for it; %llu of %llu frames without a scene\n",
                            W.st_draws / n, W.st_moved / n, W.st_lost / n, W.st_ids / n, W.st_hud / n, W.st_groups / n, W.st_ns / n / 1e6,
                            (unsigned long long)W.st_bad, (unsigned long long)W.st_frames);
        W.st_t = t; W.st_frames = W.st_ids = W.st_moved = W.st_draws = W.st_lost = W.st_groups = W.st_hud = W.st_ns = W.st_bad = 0;
    }
}
/* A record at `at`. 1: held back, the ring must keep it. */
static int wp_see(u32 op, void* p, u64 at, u32 size)
{
    if (W.hud && !W.bad) {
        const rec_draw* d = p;
        const int over = op == OP_DRAW && d->targets[0] == W.disp && d->n_targets == 1u;
        if (op == OP_PAD || op == OP_VSCONST || op == OP_PSCONST || over) {
            if (W.group) { W.to = at + size; return 1; }
            /* A group begins with pixel constants: those bound before it cannot be brought back. */
            if (op == OP_PSCONST) { W.group = 1; W.from = at; W.to = at + size; W.vs_bytes = W.last_vs_bytes; return 1; }
            if (over) wp_draw_layers(p);
        } else {
            wp_flush();
            if ((op == OP_BLIT && ((rec_blit*)p)->dst == W.disp) || (op == OP_TARGET_WRITE && ((rec_upload*)p)->tex == W.disp) ||
                ((op == OP_CLEAR_COLOR) && ((rec_clear*)p)->obj == W.disp)) W.bad = 1;
        }
    }
    if (op == OP_VSCONST) W.last_vs_bytes = ((const rec_const*)p)->bytes;
    if (op == OP_PAD) return 0;
    if (op == OP_DRAW && ((rec_draw*)p)->n_targets > 1u && ((rec_draw*)p)->depth) {
        const u64 t0 = W.stats ? now_ns() : 0;
        A.real->warp_tag(A.real->user, wp_object(p));
        if (t0) W.st_ns += now_ns() - t0;
    }
    if (op == OP_PRESENT) { wp_publish(*(u32*)p); return 0; }
    const int scene = op == OP_BLIT && (((rec_blit*)p)->linear & RSX_BE_BLIT_EDGES) && W.seen[W.cur] && W.depth && s_map[W.depth];
    if (scene) {
        W.w.ids = W.ids; W.w.was = W.was;
        if (A.real->scene_motion) A.real->scene_motion(A.real->user, s_map[W.depth], &W.w);
    }
    run(op, p);
    if (scene && W.frames) {
        const rec_blit* r = p;
        /* A split screen: one camera cannot move the other players' parts. Such a frame is shown as it is, without pictures in between. The views
         * share one viewport, so it is the transfer that tells: it carries a part of the scene. */
        if (W.w.split || r->s[2] * 5.0f < W.w.viewport[2] * 3.0f || r->s[3] * 5.0f < W.w.viewport[3] * 3.0f) { W.disp = r->dst; W.bad = 1; return 0; }
        for (u32 i = 0; i < 4u; i++) { W.w.src[i] = (float)r->s[i]; W.w.dst[i] = (float)r->d[i]; }
        W.disp = r->dst; W.bad = 0;
        W.hud = A.real->warp_scene(A.real->user, s_map[r->dst], s_map[W.depth], &W.w, W.layer);
    }
    return 0;
}
static int wp_init(void)
{
    const char *e = getenv("PS3RECOMP_FRAME_GEN"), *w = getenv("PS3RECOMP_FRAME_GEN_WARP");
    W.hz = e ? atof(e) : 0;
    const char* aa = getenv("PS3RECOMP_AA");
    W.frames = W.hz >= 30 && !(w && *w == '0') && A.real->warp_start;
    if (!W.frames && (W.hz >= 30 || !aa || strcmp(aa, "fsr") || !A.real->scene_motion)) return 0;
    if ((e = getenv("PS3RECOMP_WARP_STATS"))) W.stats = atoi(e);
    return W.on = 1;
}
/* The backend is ready only once the engine has set it up: tried when the first frame is complete. */
static int wp_ready(void)
{
    static int st;
    if (!st) {
        const char* aa = getenv("PS3RECOMP_AA");
        if (W.frames) W.frames = A.real->warp_start(A.real->user, W.hz);
        st = W.frames || (aa && !strcmp(aa, "fsr") && A.real->scene_motion) ? 1 : -1;
        memset(W.head, 0xFF, sizeof W.head); memset(W.lhead, 0xFF, sizeof W.lhead); wp_frame_reset();
    }
    return st > 0;
}
