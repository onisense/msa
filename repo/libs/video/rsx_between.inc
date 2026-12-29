/* In-between frames (MotorStorm port). Included by rsx_async_backend.c only.
 *
 * PS3RECOMP_FRAME_GEN=<hz>, 30..360: the window gets that many frames a second,
 * evenly spaced, whatever the game computes. The commands of a game frame wait
 * in the ring until it is complete, and are then run once for every tick of the
 * output clock that falls between the last frame and this one, with the camera,
 * the objects and the bones standing where they are at that moment. The picture
 * is about one game frame behind the game. A tick that cannot be drawn in time
 * is left out: the game is never held back. A game faster than the clock is shown
 * as it is. <k> 2..4 (tests): every game frame is shown as k, the last one exact.
 *
 * PS3RECOMP_FRAME_GEN_AHEAD=<0..1>: that part of a game frame is not waited for. At 0 the window shows what
 * lies between the last two frames, one game frame late; at 1 it shows the last frame at once and moves
 * everything on from there as it moved before. Less delay at the wheel, a small step when a motion changes.
 *
 * The title helps: its vertex programs use fixed registers. c0..c63 hold the
 * camera (c0-3 view-projection, c12-15 view), c45.. up to c255 a bone palette,
 * c256-259 the object's world matrix. A draw is recognised in the last frame by
 * its pipeline, targets, vertex arrays and index ranges, and among equal ones by
 * the nearest world matrix; a pass over the whole target by its corners and constants
 * (fg_flat_cost). A draw nothing matches keeps its own position and
 * still gets the in-between camera.
 *
 * The layers of the sun's shadow map stand still in the world for a while, then all move on at once: another
 * centre (c32 of their cameras; the objects' matrices count from there), another turn, another place of every
 * layer (c464..c467, not blended here). Blending across that threw shadows metres away for one picture. So the
 * map is always drawn with this frame's layers, last frame's objects are counted from the new centre
 * (fg_from_centre), and the matrix that leads into the map (c4..c7) is this frame's, moved on with the camera
 * only (fg_sun_matrix).
 *
 * A command that needs an answer at once (OP_CALL) ends the wait: such a frame,
 * and one with a camera cut, is shown once. */

#define FG_CAM   64u                       /* registers 0..63   */
#define FG_PAL  192u                       /* registers 64..255 */
#define FG_OBJ   16u                       /* registers 256..271 */
#define FG_MAX_DRAWS 8192u
#define FG_HASH  16384u
#define FG_NONE  0xFFFFFFFFu
#define FG_QUAD  1024u

typedef struct { u64 key, loose; u32 cam, pal, obj, ps, quad, next, lnext; u8 used, mrt, flat, own_obj, z, nv, step, sun; } fg_draw;   /* sun: 1.. the layer of the shadow map, 0 none */
typedef struct { u32 at, bytes; } fg_blob;
typedef struct {
    u32 n, n_cam, n_pal, n_obj, n_ps, n_quad, cap_cam, cap_pal, cap_obj, cap_ps, cap_quad;
    float *cam, *pal, *obj; fg_blob *ps, *quad;
    u8* bytes; u32 n_bytes, cap_bytes;
    fg_draw d[FG_MAX_DRAWS];
    u32 last_sun;
    int valid;
} fg_frame;

static struct {
    u32 mul, mul_n;                      /* quarters of a tick per shown frame, and for how long it should change */
    u32 k, cur; int stats; u64 tick;      /* ns between frames of the output clock, 0: k times */
    fg_frame* f[2];
    float s_vs[VS_CAP / 4u];               /* scan state: constants as of the last scanned record */
    int new_cam, new_pal, new_obj;
    float ahead;                           /* PS3RECOMP_FRAME_GEN_AHEAD */
    float moved, at; int trace;            /* the camera since the last frame; the moment drawn; a line per picture */
    u32 match[FG_MAX_DRAWS]; u32 head[FG_HASH], lhead[FG_HASH];
    u32* cam_pair; u32 cap_pair;
    /* running a pass */
    u32 pass[N_HANDLES]; u8 eph[N_HANDLES]; u32 eph_list[4096], n_eph;
    float base_vs[VS_CAP / 4u], o_vs[VS_CAP / 4u]; u32 vs_bytes, base_vs_bytes;
    u8 *ps, *base_ps, *o_ps; u32 ps_bytes, base_ps_bytes, ps_cap;
    u64 o_cam_id, o_pal_id;                 /* which camera and bones stand in o_vs */
    u64 last_present, period, run_ns, t_game, out, lag;
    u64 st_frames, st_shown, st_direct, st_cut, st_draws, st_exact, st_loose, st_pass_ns, st_scan_ns, st_skip, st_run_ns, st_late, st_clamp, st_mul, st_exact_only, st_held, st_flat, st_odd, st_view;
} F;

/* PS3RECOMP_FRAME_GEN_DUMP=<dir>: once <dir>/go exists, what the matching sees of the next 120 frames, for a look
 * without the game: counts, draws, matches, cameras, objects, constants, corners, c464..c467 of every draw, bones. */
static struct { const char* dir; int on; u32 n; float (*hi)[16]; } fg_dump;

static int fg_grow(void** p, u32* cap, u32 need, size_t each)
{
    if (need <= *cap) return 1;
    u32 n = *cap ? *cap : 256u;
    while (n < need) n *= 2u;
    void* q = realloc(*p, (size_t)n * each);
    if (!q) return 0;
    *p = q; *cap = n;
    return 1;
}
static u32 fg_bytes(fg_frame* f, const void* src, u32 n)
{
    if (!fg_grow((void**)&f->bytes, &f->cap_bytes, f->n_bytes + n, 1)) return FG_NONE;
    const u32 at = f->n_bytes;
    memcpy(f->bytes + at, src, n);
    f->n_bytes += (n + 15u) & ~15u;
    if (f->n_bytes > f->cap_bytes) fg_grow((void**)&f->bytes, &f->cap_bytes, f->n_bytes, 1);
    return at;
}
static void fg_frame_reset(fg_frame* f) { f->n = f->n_cam = f->n_pal = f->n_obj = f->n_ps = f->n_quad = f->n_bytes = 0; f->last_sun = FG_NONE; f->valid = 1; }

static u64 fg_mix(u64 h, u64 v) { h ^= v; h *= 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
static void fg_keys(const rec_draw* d, fg_draw* o)
{
    u64 h = fg_mix(0x1234567u, ((u64)d->pipeline << 8) | d->topology);
    h = fg_mix(h, ((u64)d->depth << 32) | d->targets[0]);
    u64 l = h;
    const struct rsx_geom_job* j = d->job;
    if (j) {
        l = fg_mix(l, ((u64)j->n_arr << 32) | j->n_idx);
        for (u32 i = 0; i < j->n_arr; i++) { l = fg_mix(l, j->arr[i].count); h = fg_mix(h, ((u64)j->arr[i].first << 32) | j->arr[i].count); }
        for (u32 i = 0; i < j->n_idx; i++) { l = fg_mix(l, j->idx[i].count); h = fg_mix(h, ((u64)j->idx[i].first << 32) | j->idx[i].count); }
        if (j->n_idx) h = fg_mix(h, ((u64)j->ia.offset << 32) | j->base_index);
        for (u32 i = 0; i < j->layout.count; i++) h = fg_mix(h, j->plan.attr[j->layout.attrs[i]].desc.offset);
    } else l = h = fg_mix(h, d->vertex_count);
    o->key = h; o->loose = l;
}

/* ---- scanning: as records arrive ----------------------------------------- */

static void fg_scan(u32 op, const void* p)
{
    fg_frame* f = F.f[F.cur];
    if (op == OP_VSCONST) {
        const rec_const* r = p;
        memcpy((u8*)F.s_vs + r->lo, r + 1, r->hi - r->lo);
        const u32 lo = r->lo / 16u, hi = (r->hi + 15u) / 16u;
        if (lo < FG_CAM) F.new_cam = 1;
        if (lo < 256u && hi > FG_CAM) F.new_pal = 1;
        if (lo < 256u + FG_OBJ && hi > 256u) F.new_obj = 1;
    } else if (op == OP_PSCONST) {
        const rec_const* r = p;
        if (!fg_grow((void**)&f->ps, &f->cap_ps, f->n_ps + 1u, sizeof *f->ps)) return;
        const u32 at = fg_bytes(f, r + 1, r->bytes);
        f->ps[f->n_ps++] = (fg_blob){ at, at == FG_NONE ? 0 : r->bytes };
    } else if (op == OP_DRAW) {
        if (f->n == FG_MAX_DRAWS) { f->valid = 0; return; }
        if (F.new_cam || !f->n_cam) {
            if (!fg_grow((void**)&f->cam, &f->cap_cam, f->n_cam + 1u, FG_CAM * 16u)) { f->valid = 0; return; }
            memcpy(f->cam + (size_t)f->n_cam++ * FG_CAM * 4u, F.s_vs, FG_CAM * 16u);
        }
        if (F.new_pal || !f->n_pal) {
            if (!fg_grow((void**)&f->pal, &f->cap_pal, f->n_pal + 1u, FG_PAL * 16u)) { f->valid = 0; return; }
            memcpy(f->pal + (size_t)f->n_pal++ * FG_PAL * 4u, F.s_vs + FG_CAM * 4u, FG_PAL * 16u);
        }
        if (F.new_obj || !f->n_obj) {
            if (!fg_grow((void**)&f->obj, &f->cap_obj, f->n_obj + 1u, FG_OBJ * 16u)) { f->valid = 0; return; }
            memcpy(f->obj + (size_t)f->n_obj++ * FG_OBJ * 4u, F.s_vs + 1024u, FG_OBJ * 16u);
        }
        F.new_cam = F.new_pal = F.new_obj = 0;
        const rec_draw* d = p;
        fg_draw* o = &f->d[f->n++];
        *o = (fg_draw){ .cam = f->n_cam - 1u, .pal = f->n_pal - 1u, .obj = f->n_obj - 1u,
                        .ps = f->n_ps ? f->n_ps - 1u : FG_NONE, .quad = FG_NONE, .mrt = d->n_targets > 1u,
                        .flat = !d->depth, .z = d->depth != 0 };
        const float* c = f->cam + (size_t)o->cam * FG_CAM * 4u;
        o->sun = 0;
        if (o->z && !o->mrt && c[3] == 0 && c[7] == 0 && c[11] == 0 && c[15] == 1.0f && c[12] == 0 && c[13] == 0) {
            const fg_draw* l = f->last_sun == FG_NONE ? NULL : &f->d[f->last_sun];
            o->sun = !l ? 1u : l->cam == o->cam || !memcmp(f->cam + (size_t)l->cam * FG_CAM * 4u + 128u, c + 128u, 12u) ? l->sun : l->sun < 255u ? l->sun + 1u : 255u;
            f->last_sun = f->n - 1u;
        }
        fg_keys(d, o);
        if (fg_dump.hi) memcpy(fg_dump.hi[f->n - 1u], F.s_vs + 464u * 4u, 64u);
    }
}
static void fg_dump_frame(int match)
{
    char name[512];
    if (!fg_dump.on) {
        static u32 look;
        if (look++ % 8u) return;
        snprintf(name, sizeof name, "%s/go", fg_dump.dir);
        if (access(name, F_OK)) return;
        fg_dump.on = 1;
    }
    if (fg_dump.n >= 120u) return;
    const fg_frame* f = F.f[F.cur];
    snprintf(name, sizeof name, "%s/m%03u.bin", fg_dump.dir, fg_dump.n++);
    FILE* o = fopen(name, "wb");
    if (!o) return;
    const u32 h[12] = { 0x31474D46u, A.presents_done, f->n, f->n_cam, f->n_obj, f->n_ps, f->n_quad, f->n_bytes, (u32)match, (u32)sizeof(fg_draw), f->n_pal, 0 };
    fwrite(h, sizeof h, 1, o);
    fwrite(f->d, sizeof(fg_draw), f->n, o); fwrite(F.match, 4, f->n, o);
    fwrite(f->cam, FG_CAM * 16u, f->n_cam, o); fwrite(f->obj, FG_OBJ * 16u, f->n_obj, o);
    fwrite(f->ps, sizeof(fg_blob), f->n_ps, o); fwrite(f->quad, sizeof(fg_blob), f->n_quad, o);
    fwrite(f->bytes, 1, f->n_bytes, o); fwrite(fg_dump.hi, 64, f->n, o);
    fwrite(f->pal, FG_PAL * 16u, f->n_pal, o);
    fclose(o);
}

/* ---- matching ------------------------------------------------------------ */

static float fg_abs(float v) { return v < 0 ? -v : v; }
static float fg_sqrt(float v) { return v > 0 ? _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(v))) : 0; }
static float fg_far(const float* a, const float* b)
{
    float e = 0;
    for (u32 i = 0; i < 16u; i++) e += fg_abs(a[i] - b[i]);
    return e == e ? e : 1e30f;
}
/* An object's four registers in the last frame, counted from where this frame's layer of the shadow map stands. */
static const float* fg_from_centre(const fg_frame* q, const fg_draw* p, const fg_frame* f, const fg_draw* c, float* tmp)
{
    const float* a = q->obj + (size_t)p->obj * FG_OBJ * 4u;
    if (!c->sun || !p->sun) return a;
    const float *x = q->cam + (size_t)p->cam * FG_CAM * 4u + 128u, *y = f->cam + (size_t)c->cam * FG_CAM * 4u + 128u;
    if (x[0] == y[0] && x[1] == y[1] && x[2] == y[2]) return a;
    memcpy(tmp, a, 64u);
    for (u32 i = 0; i < 3u; i++) tmp[12u + i] += x[i] - y[i];
    return tmp;
}
/* A quad drawn over the whole target often carries the view rays in its corners. */
static void fg_note_quads(u64 from, u64 to)
{
    fg_frame* f = F.f[F.cur];
    u32 i = 0;
    for (u64 at = from; at < to; ) {
        const rec_hdr* h = (const rec_hdr*)(A.ring + (at & (RING_BYTES - 1u)));
        at += h->size;
        if (h->op != OP_DRAW) continue;
        const rec_draw* d = (const rec_draw*)((const u8*)h + 16);
        fg_draw* o = &f->d[i++];
        const struct rsx_geom_job* j = d->job;
        if (!j || j->n_idx || (!j->prebuilt && (j->n_arr != 1u || j->arr[0].count > 6u))) continue;
        job_wait(d->job_seq, 0);
        const u32 n = j->uploaded * j->layout.stride;
        if (!j->ok || !n || n > FG_QUAD || j->uploaded > 6u) continue;
        if (!fg_grow((void**)&f->quad, &f->cap_quad, f->n_quad + 1u, sizeof *f->quad)) continue;
        const u32 b = fg_bytes(f, j->verts, n);
        if (b == FG_NONE) continue;
        f->quad[f->n_quad] = (fg_blob){ b, n };
        o->quad = f->n_quad++; o->flat = 1; o->nv = (u8)j->uploaded; o->step = (u8)(j->layout.stride / 4u);
    }
}
/* Passes over the whole target (glow, blur, shading, the HUD) have no object: c256.. still holds that of
 * some earlier draw, and their few vertices lie in a ring, so that an equal address says nothing either.
 * What tells the steps of a blur apart is what they are given: corners, pixel constants, c0..c63.
 * 0 the same .. 1 nothing alike. (Matched by the object, one step now and then got the corners of another,
 * and the glow of the scene lay over a quarter of the picture for a moment.) */
static float fg_unlike(const float* a, const float* b, u32 n)
{
    float d = 0, m = 1e-6f;
    for (u32 i = 0; i < n; i++) {
        const float x = fg_abs(a[i]), y = fg_abs(b[i]);
        if (!(x < 1e15f) || !(y < 1e15f)) { if (memcmp(&a[i], &b[i], 4)) d += 1; continue; }
        d += fg_abs(a[i] - b[i]); m += x + y;
    }
    d /= m;
    return d < 1 ? d : 1;
}
/* A few corners with a depth buffer are a piece of the scene: a wall or a hill that throws a shadow, a glow.
 * They are the same piece only when the corners stand where they stood. (A wall blended with the next one
 * in the list covered the sun for one picture.) */
static int fg_same_corners(const fg_frame* q, const fg_draw* p, const fg_frame* f, const fg_draw* c)
{
    if (p->quad == FG_NONE || c->quad == FG_NONE || p->nv != c->nv || p->step != c->step || c->step < 3u) return 0;
    const u8 *a = q->bytes + q->quad[p->quad].at, *b = f->bytes + f->quad[c->quad].at;
    for (u32 v = 0; v < c->nv; v++)
        if (memcmp(a + v * c->step * 4u, b + v * c->step * 4u, 12u)) return 0;
    return 1;
}
/* Two draws with cameras of another scale belong to different views: the layers of the shadow map hold the
 * same objects at the same places. A camera that turns keeps its scale. */
static int fg_other_view(const float* a, const float* b)
{
    for (u32 r = 0; r < 2u; r++, a += 4, b += 4) {
        const float x = fg_sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]), y = fg_sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
        if (fg_abs(x - y) > 0.1f * (x + y)) return 1;
    }
    return 0;
}
static float fg_flat_cost(const fg_frame* q, const fg_draw* p, const fg_frame* f, const fg_draw* c, float best)
{
    float e = 0;
    if ((p->quad == FG_NONE) != (c->quad == FG_NONE) || (p->ps == FG_NONE) != (c->ps == FG_NONE)) return 1e30f;
    if (c->quad != FG_NONE) {
        const fg_blob x = q->quad[p->quad], y = f->quad[c->quad];
        if (x.bytes != y.bytes) return 1e30f;
        /* The largest step of any number, against the largest number: 1/2 between two sizes of a texture,
         * a few hundredths when the view turns. */
        const float *a = (const float*)(q->bytes + x.at), *b = (const float*)(f->bytes + y.at);
        float step = 0, top = 1e-6f;
        for (u32 i = 0; i < x.bytes / 4u; i++) {
            const float u = fg_abs(a[i]), v = fg_abs(b[i]), w = fg_abs(a[i] - b[i]);
            if (!(u < 1e15f) || !(v < 1e15f)) continue;     /* packed colours and the like */
            if (w > step) step = w;
            if (u > top) top = u;
            if (v > top) top = v;
        }
        e += step / top;
        if (e >= best) return e;
    }
    if (c->ps != FG_NONE) {
        const fg_blob x = q->ps[p->ps], y = f->ps[c->ps];
        if (x.bytes != y.bytes) return 1e30f;
        if (x.at != FG_NONE && y.at != FG_NONE) e += fg_unlike((const float*)(q->bytes + x.at), (const float*)(f->bytes + y.at), x.bytes / 4u);
        if (e >= best) return e;
    }
    /* Alike in all of that, a glow on a car is still told from the next one by where it stands. */
    float tmp[16];
    const float w = fg_far(f->obj + (size_t)c->obj * FG_OBJ * 4u, fg_from_centre(q, p, f, c, tmp));
    return e + fg_unlike(q->cam + (size_t)p->cam * FG_CAM * 4u, f->cam + (size_t)c->cam * FG_CAM * 4u, FG_CAM * 4u) + 1e-4f * (w < 12.0f ? w / 12.0f : 1.0f);
}
#define FG_FLAT_MAX 0.35f                       /* less alike than this: another pass, or a new one */

static int fg_match(void)                       /* 0: a cut, show the frame once */
{
    fg_frame *f = F.f[F.cur], *q = F.f[F.cur ^ 1u];
    if (!f->valid || !q->valid || !f->n || !q->n) return 0;
    memset(F.head, 0xFF, sizeof F.head); memset(F.lhead, 0xFF, sizeof F.lhead);
    for (u32 i = q->n; i--; ) {                  /* chains in drawing order */
        fg_draw* d = &q->d[i];
        u32* a = &F.head[d->key >> 50]; u32* b = &F.lhead[d->loose >> 50];
        d->used = 0; d->next = *a; *a = i; d->lnext = *b; *b = i;
    }
    if (!fg_grow((void**)&F.cam_pair, &F.cap_pair, f->n_cam, 4u)) return 0;
    memset(F.cam_pair, 0xFF, f->n_cam * 4u);
    u32 exact = 0, loose = 0; float tmp[16];
#define OTHER_VIEW(o) ((o)->sun || d->sun ? (o)->sun != d->sun : fg_other_view(q->cam + (size_t)(o)->cam * FG_CAM * 4u, f->cam + (size_t)d->cam * FG_CAM * 4u))
    for (u32 pass = 0; pass < 2u; pass++)
        for (u32 i = 0; i < f->n; i++) {
            fg_draw* d = &f->d[i];
            if (!pass) F.match[i] = FG_NONE; else if (F.match[i] != FG_NONE) continue;
            if (d->flat) {
                if (!pass) continue;
                float best = FG_FLAT_MAX; u32 hit = FG_NONE;
                for (u32 k = F.lhead[d->loose >> 50]; k != FG_NONE; k = q->d[k].lnext) {
                    if (q->d[k].used || !q->d[k].flat || q->d[k].loose != d->loose) continue;
                    if (d->z && (!fg_same_corners(q, &q->d[k], f, d) || OTHER_VIEW(&q->d[k]))) continue;
                    const float e = fg_flat_cost(q, &q->d[k], f, d, best);
                    if (e < best) { best = e; hit = k; if (e == 0) break; }
                }
                if (hit == FG_NONE) { F.st_odd++; continue; }
                d->own_obj = fg_far(f->obj + (size_t)d->obj * FG_OBJ * 4u, fg_from_centre(q, &q->d[hit], f, d, tmp)) > 12.0f;
                q->d[hit].used = 1; F.match[i] = hit; loose++; F.st_flat++;
                if (F.cam_pair[d->cam] == FG_NONE) F.cam_pair[d->cam] = q->d[hit].cam;
                continue;
            }
            const float* w = f->obj + (size_t)d->obj * FG_OBJ * 4u;
            float best = 1e30f; u32 hit = FG_NONE;
            for (u32 k = pass ? F.lhead[d->loose >> 50] : F.head[d->key >> 50]; k != FG_NONE; k = pass ? q->d[k].lnext : q->d[k].next) {
                const fg_draw* o = &q->d[k];
                if (o->used || o->flat || (pass ? o->loose != d->loose : o->key != d->key)) continue;
                if (OTHER_VIEW(o)) { F.st_view++; continue; }
                const float e = fg_far(w, fg_from_centre(q, o, f, d, tmp));
                if (e < best) { best = e; hit = k; if (e == 0) break; }
            }
            if (hit == FG_NONE) continue;
            /* a jump of more than 12 units is another object, or a respawn */
            const float* v = fg_from_centre(q, &q->d[hit], f, d, tmp);
            if (fg_abs(w[12] - v[12]) + fg_abs(w[13] - v[13]) + fg_abs(w[14] - v[14]) > 12.0f) continue;
            q->d[hit].used = 1; F.match[i] = hit;
            if (pass) loose++; else exact++;
            if (F.cam_pair[d->cam] == FG_NONE) F.cam_pair[d->cam] = q->d[hit].cam;
        }
#undef OTHER_VIEW
    /* What just came into a layer of the shadow map stood in another one, most likely: the same place in the world. */
    for (u32 i = 0; i < f->n; i++) {
        const fg_draw* d = &f->d[i];
        if (!d->sun || d->flat || F.match[i] != FG_NONE) continue;
        const float* w = f->obj + (size_t)d->obj * FG_OBJ * 4u;
        float best = 12.0f;
        for (u32 k = F.lhead[d->loose >> 50]; k != FG_NONE; k = q->d[k].lnext) {
            const fg_draw* o = &q->d[k];
            if (!o->sun || o->flat || o->loose != d->loose) continue;
            const float e = fg_far(w, fg_from_centre(q, o, f, d, tmp));
            if (e < best) { best = e; F.match[i] = k; if (e == 0) break; }
        }
        if (F.match[i] != FG_NONE) loose++;
    }
    F.st_draws += f->n; F.st_exact += exact; F.st_loose += loose;
    if ((exact + loose) * 2u < f->n) return 0;
    if (F.trace) for (u32 i = 0; i < f->n; i++) {
        if (!f->d[i].sun || F.match[i] == FG_NONE || !q->d[F.match[i]].sun) continue;
        const float *x = q->cam + (size_t)q->d[F.match[i]].cam * FG_CAM * 4u + 128u, *y = f->cam + (size_t)f->d[i].cam * FG_CAM * 4u + 128u;
        if (memcmp(x, y, 12u)) fprintf(stderr, "[sun] the shadow map moves on by %.1f %.1f %.1f at frame %u\n", y[0] - x[0], y[1] - x[1], y[2] - x[2], A.presents_done);
        break;
    }
    /* The main camera: that of the draws into the shading targets. */
    F.moved = -1.0f;
    for (u32 i = f->n; i--; ) {
        if (!f->d[i].mrt || F.match[i] == FG_NONE) continue;
        const float* c = f->cam + (size_t)f->d[i].cam * FG_CAM * 4u + 48u;
        const float* p = q->cam + (size_t)q->d[F.match[i]].cam * FG_CAM * 4u + 48u;
        /* Everything is drawn relative to the camera, the view only turns; c32 is where it stands. */
        const float* e = c + 80u; const float* o = p + 80u;
        const float move = fg_abs(e[0] - o[0]) + fg_abs(e[1] - o[1]) + fg_abs(e[2] - o[2]);
        for (u32 r = 0; r < 3u; r++) {
            float dot = 0, cc = 0, pp = 0;
            for (u32 x = 0; x < 3u; x++) {
                dot += c[r * 4 + x] * p[r * 4 + x]; cc += c[r * 4 + x] * c[r * 4 + x]; pp += p[r * 4 + x] * p[r * 4 + x];
            }
            if (cc > 0.5f && pp > 0.5f && cc < 2.0f && pp < 2.0f && dot < 0.8f) return 0;
        }
        F.moved = move;
        if (move > 20.0f) return 0;
        break;
    }
    return 1;
}

/* ---- blending ------------------------------------------------------------ */

static void fg_lerp(float* o, const float* a, const float* b, float t, u32 n)
{
    for (u32 i = 0; i < n; i++) o[i] = a[i] + (b[i] - a[i]) * t;
    /* An unused register may hold anything, NaN included: keep this frame's. */
    for (u32 i = 0; i < n; i++) if (!(fg_abs(o[i]) < 1e30f)) o[i] = b[i];
}
static void fg_quat(const float m[3][3], float q[4])
{
    const float tr = m[0][0] + m[1][1] + m[2][2];
    if (tr > 0) {
        const float s = fg_sqrt(tr + 1.0f) * 2.0f;
        q[3] = s / 4; q[0] = (m[1][2] - m[2][1]) / s; q[1] = (m[2][0] - m[0][2]) / s; q[2] = (m[0][1] - m[1][0]) / s;
    } else {
        const int i = m[0][0] > m[1][1] ? (m[0][0] > m[2][2] ? 0 : 2) : (m[1][1] > m[2][2] ? 1 : 2), j = (i + 1) % 3, k = (i + 2) % 3;
        const float s = fg_sqrt(m[i][i] - m[j][j] - m[k][k] + 1.0f) * 2.0f;
        if (s < 1e-6f) { q[0] = q[1] = q[2] = 0; q[3] = 1; return; }
        q[i] = s / 4; q[3] = (m[j][k] - m[k][j]) / s; q[j] = (m[i][j] + m[j][i]) / s; q[k] = (m[i][k] + m[k][i]) / s;
    }
}
/* Four registers, the images of x, y, z and the origin. A turn is taken around its axis: a wheel
 * that turns a third of the way round between two frames must not shrink on the way. */
static void fg_world(float* o, const float* a, const float* b, float t)
{
    fg_lerp(o, a, b, t, 16u);
    float ma[3][3], mb[3][3], la[3], lb[3], worst = 1;
    for (u32 r = 0; r < 3u; r++) {
        la[r] = fg_sqrt(a[r*4]*a[r*4] + a[r*4+1]*a[r*4+1] + a[r*4+2]*a[r*4+2]);
        lb[r] = fg_sqrt(b[r*4]*b[r*4] + b[r*4+1]*b[r*4+1] + b[r*4+2]*b[r*4+2]);
        if (!(la[r] > 1e-6f && lb[r] > 1e-6f)) return;
        float dot = 0;
        for (u32 x = 0; x < 3u; x++) { ma[r][x] = a[r*4+x] / la[r]; mb[r][x] = b[r*4+x] / lb[r]; dot += ma[r][x] * mb[r][x]; }
        if (dot < worst) worst = dot;
    }
    if (!(worst < 0.9998f)) return;
    #define DET(m) (m[0][0]*(m[1][1]*m[2][2]-m[1][2]*m[2][1]) - m[0][1]*(m[1][0]*m[2][2]-m[1][2]*m[2][0]) + m[0][2]*(m[1][0]*m[2][1]-m[1][1]*m[2][0]))
    const float da = DET(ma), db = DET(mb);
    #undef DET
    if (fg_abs(da) < 0.98f || fg_abs(db) < 0.98f || (da < 0) != (db < 0)) return;     /* sheared: stay with the plain blend */
    const float sg = da < 0 ? -1.0f : 1.0f;                                          /* mirrored: turn the other three */
    for (u32 r = 0; r < 3u; r++) for (u32 x = 0; x < 3u; x++) { ma[r][x] *= sg; mb[r][x] *= sg; }
    float qa[4], qb[4], q[4], dot = 0, len = 0;
    fg_quat(ma, qa); fg_quat(mb, qb);
    for (u32 i = 0; i < 4u; i++) dot += qa[i] * qb[i];
    const float s = dot < 0 ? -1.0f : 1.0f; dot *= s;
    float wa = 1 - t, wb = t;
    if (dot < 0.9995f) {
        /* sin and cos without libm: halving the angle exactly is all k = 2 needs, more is repeated halving */
        const float th = __builtin_acosf(dot), sn = __builtin_sinf(th);
        wa = __builtin_sinf((1 - t) * th) / sn; wb = __builtin_sinf(t * th) / sn;
    }
    for (u32 i = 0; i < 4u; i++) { q[i] = qa[i] * wa + qb[i] * s * wb; len += q[i] * q[i]; }
    len = fg_sqrt(len); for (u32 i = 0; i < 4u; i++) q[i] /= len;
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float m[3][3] = { { 1-2*(y*y+z*z), 2*(x*y+z*w), 2*(x*z-y*w) }, { 2*(x*y-z*w), 1-2*(x*x+z*z), 2*(y*z+x*w) }, { 2*(x*z+y*w), 2*(y*z-x*w), 1-2*(x*x+y*y) } };
    for (u32 r = 0; r < 3u; r++) {
        const float l = (la[r] + (lb[r] - la[r]) * t) * sg;
        for (u32 c = 0; c < 3u; c++) o[r*4+c] = m[r][c] * l;
    }
}

/* ---- running the frame --------------------------------------------------- */

/* c4..c7 at the moment t when the shadow map moved on between the two cameras: see the top. c32 is where the camera
 * stands, and what c4..c7 is given counts from there. */
static void fg_sun_matrix(float* o, const float* a, const float* b, float t)
{
    if (!memcmp(a + 16u, b + 16u, 48u)) return;
    memcpy(o + 16u, b + 16u, 64u);
    /* The same map in other words: c8..c11 the sun's own camera, c45..c52 sizes and places of the layers, c61. */
    memcpy(o + 32u, b + 32u, 64u); memcpy(o + 180u, b + 180u, 128u); memcpy(o + 244u, b + 244u, 16u);
    for (u32 r = 0; r < 3u; r++) {
        const float d = (b[128u + r] - a[128u + r]) * (t - 1.0f);
        if (fg_abs(d) < 40.0f) for (u32 x = 0; x < 3u; x++) o[28u + x] += d * b[16u + r * 4u + x];
    }
}
static void fg_draw_between(rec_draw* d, u32 i, float t, int consume)
{
    const rsx_draw_backend* b = A.real;
    fg_frame *f = F.f[F.cur], *q = F.f[F.cur ^ 1u];
    const fg_draw* c = &f->d[i];
    const fg_draw* p = F.match[i] == FG_NONE ? NULL : &q->d[F.match[i]];
    /* o_vs keeps what the last draw left there: most draws share the camera and the bones. */
    float tmp[16];
    const float* n = f->obj + (size_t)c->obj * FG_OBJ * 4u;
    const float* a = p && !c->own_obj ? fg_from_centre(q, p, f, c, tmp) : n;
    const u32 pcam = c->sun ? FG_NONE : p ? p->cam : c->flat && !c->z ? FG_NONE : F.cam_pair[c->cam];
    const u32 ppal = p && !c->flat && a != tmp ? p->pal : FG_NONE;
    const u64 cam_id = ((u64)pcam << 32) | c->cam, pal_id = ((u64)ppal << 32) | c->pal;
    if (cam_id != F.o_cam_id) {
        const float* n = f->cam + (size_t)c->cam * FG_CAM * 4u;
        if (pcam != FG_NONE) {
            const float* l = q->cam + (size_t)pcam * FG_CAM * 4u;
            fg_lerp(F.o_vs, l, n, t, FG_CAM * 4u); fg_sun_matrix(F.o_vs, l, n, t);
        }
        else memcpy(F.o_vs, n, FG_CAM * 16u);
        F.o_cam_id = cam_id;
    }
    if (pal_id != F.o_pal_id) {
        const float* n = f->pal + (size_t)c->pal * FG_PAL * 4u;
        if (ppal != FG_NONE) fg_lerp(F.o_vs + FG_CAM * 4u, q->pal + (size_t)ppal * FG_PAL * 4u, n, t, FG_PAL * 4u);
        else memcpy(F.o_vs + FG_CAM * 4u, n, FG_PAL * 16u);
        F.o_pal_id = pal_id;
    }
    if (a == tmp) {
        fg_world(F.o_vs + 1024u, a, n, t);
        memcpy(F.o_vs + 1040u, n + 16u, (FG_OBJ - 4u) * 16u);
    } else if (memcmp(a, n, FG_OBJ * 16u)) {
        fg_world(F.o_vs + 1024u, a, n, t);
        fg_lerp(F.o_vs + 1040u, a + 16u, n + 16u, t, (FG_OBJ - 4u) * 4u);
    } else memcpy(F.o_vs + 1024u, n, FG_OBJ * 16u);
    bind_vs(F.o_vs, F.vs_bytes);
    if (p && p->ps != FG_NONE && c->ps != FG_NONE) {
        const fg_blob x = q->ps[p->ps], y = f->ps[c->ps];
        /* Moved on past this frame, a light that was just switched on would become twice as bright. */
        if (x.bytes == y.bytes && x.bytes && x.bytes <= F.ps_cap && memcmp(q->bytes + x.at, f->bytes + y.at, x.bytes) &&
            !(t > 1.0f && fg_unlike((const float*)(q->bytes + x.at), (const float*)(f->bytes + y.at), x.bytes / 4u) > 0.1f)) {
            fg_lerp((float*)F.o_ps, (const float*)(q->bytes + x.at), (const float*)(f->bytes + y.at), t, x.bytes / 4u);
            b->bind_ps_constants(b->user, F.o_ps, x.bytes);
        } else b->bind_ps_constants(b->user, F.ps, F.ps_bytes);
    } else if (F.ps_bytes) b->bind_ps_constants(b->user, F.ps, F.ps_bytes);
    float quad[FG_QUAD / 4u];
    const void* verts = NULL;
    if (p && p->quad != FG_NONE && c->quad != FG_NONE && d->job) {
        const fg_blob x = q->quad[p->quad], y = f->quad[c->quad];
        const u32 stride = d->job->layout.stride;
        if (x.bytes == y.bytes && stride >= 16u && memcmp(q->bytes + x.at, f->bytes + y.at, x.bytes)) {
            int same = 1;                          /* only when the corners themselves stand still */
            for (u32 v = 0; v < x.bytes && same; v += stride) same = !memcmp(q->bytes + x.at + v, f->bytes + y.at + v, 16u);
            if (same) { fg_lerp(quad, (const float*)(q->bytes + x.at), (const float*)(f->bytes + y.at), t, x.bytes / 4u); verts = quad; }
        }
    }
    do_draw(d, verts, consume);
}
static void fg_ps_keep(const rec_const* r)
{
    if (r->bytes > F.ps_cap) {
        F.ps = realloc(F.ps, r->bytes); F.base_ps = realloc(F.base_ps, r->bytes); F.o_ps = realloc(F.o_ps, r->bytes);
        if (!F.ps || !F.base_ps || !F.o_ps) abort();
        F.ps_cap = r->bytes;
    }
    memcpy(F.ps, r + 1, r->bytes); F.ps_bytes = r->bytes;
}
static void t0_done(u64 t0)
{
    const u64 d = now_ns() - t0;
    F.run_ns = F.run_ns ? (F.run_ns * 7u + d) / 8u : d;
    F.st_run_ns += d;
}
static void fg_run(u64 from, u64 to, int first, int last, float t)
{
    const rsx_draw_backend* b = A.real;
    void* u = b->user;
    u32 i = 0;
    const int mix = fg_abs(t - 1.0f) > 0.001f;
    const u64 t0 = now_ns();
    F.at = t;
    F.o_cam_id = F.o_pal_id = ~0ull;
    if (first) {
        A.keep = !last && b->keep_begin && b->draw_kept;
        if (A.keep) b->keep_begin(u);
    }
    if (!last) { memcpy(F.pass, A.map, sizeof F.pass); s_map = F.pass; F.n_eph = 0; }
    if (!first) {                                /* the constants as they stood when the frame began */
        memcpy(A.b_vs, F.base_vs, VS_CAP); F.vs_bytes = F.base_vs_bytes;
        memcpy(F.ps, F.base_ps, F.base_ps_bytes); F.ps_bytes = F.base_ps_bytes;
        if (F.vs_bytes) bind_vs(A.b_vs, F.vs_bytes);
        if (F.ps_bytes) b->bind_ps_constants(u, F.ps, F.ps_bytes);
    } else {
        memcpy(F.base_vs, A.b_vs, VS_CAP); F.base_vs_bytes = F.vs_bytes;
        if (F.ps_bytes) memcpy(F.base_ps, F.ps, F.ps_bytes);
        F.base_ps_bytes = F.ps_bytes;
    }
    if (mix) memcpy(F.o_vs, A.b_vs, VS_CAP);
    for (u64 at = from; at < to; ) {
        rec_hdr* h = (rec_hdr*)(A.ring + (at & (RING_BYTES - 1u)));
        void* p = (u8*)h + 16;
        rec_make* m = p;
        rec_upload* up = p;
        at += h->size;
        switch (h->op) {
        case OP_PAD: case OP_PRESENT: break;
        case OP_VSCONST: { const rec_const* r = p;
            F.vs_bytes = r->bytes;
            if (!mix || last) memcpy(A.b_vs + r->lo, r + 1, r->hi - r->lo);   /* else nobody reads them */
            if (!mix) bind_vs(A.b_vs, r->bytes);
            else {                               /* the registers below come from fg_draw_between */
                const u32 own = (FG_CAM + FG_PAL + FG_OBJ) * 16u, lo = r->lo > own ? r->lo : own;
                if (r->hi > lo) memcpy((u8*)F.o_vs + lo, (const u8*)(r + 1) + (lo - r->lo), r->hi - lo);
            }
            break; }
        case OP_PSCONST: fg_ps_keep(p); if (!mix) b->bind_ps_constants(u, F.ps, F.ps_bytes); break;
        case OP_DRAW: if (!mix) do_draw(p, NULL, last); else fg_draw_between(p, i, t, last); i++; break;
        case OP_TEX_CREATE: case OP_TEX_CREATE_3D: if (first) { run(h->op, p); m->prev = s_map[m->virt]; } else s_map[m->virt] = m->prev; break;
        case OP_TEX_UPLOAD: case OP_TEX_UPLOAD_3D: if (first) run(h->op, p); break;
        case OP_TARGET_WRITE:
            if (last) run(h->op, p);
            else b->color_target_write(u, s_map[up->tex], up->x, up->y, up->w, up->h, up->heap ? up->heap : (void*)(up + 1), up->row_bytes);
            break;
        case OP_COLOR_SNAP: case OP_COLOR_SUBRECT: case OP_DEPTH_AS_COLOR: case OP_RG16F:
            run(h->op, p);
            if (!last && F.n_eph < 4096u) { F.eph[m->virt] = 1; F.eph_list[F.n_eph++] = m->virt; }
            break;
        case OP_RELEASE: { const u32 v = *(u32*)p;
            if (last) run(h->op, p);
            else { if (F.eph[v]) { F.eph[v] = 0; if (s_map[v]) b->texture_release(u, s_map[v]); } s_map[v] = 0; }
            break; }
        case OP_READBACK: if (last) run(h->op, p); break;
        default: run(h->op, p); break;
        }
    }
    if (!last) {
        for (u32 k = 0; k < F.n_eph; k++) {
            const u32 v = F.eph_list[k];
            if (F.eph[v]) { F.eph[v] = 0; if (s_map[v]) b->texture_release(u, s_map[v]); }
        }
        s_map = A.map;
    } else if (mix) {                            /* the next frame may start with a draw that changes no constant */
        if (F.vs_bytes) bind_vs(A.b_vs, F.vs_bytes);
        if (F.ps_bytes) b->bind_ps_constants(u, F.ps, F.ps_bytes);
    }
    if (last) A.keep = 0;
    t0_done(t0);
}
static void fg_sleep_until(u64 t)
{
    const struct timespec ts = { (time_t)(t / 1000000000ull), (long)(t % 1000000000ull) };
    if (now_ns() < t) while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) { }
}
static void fg_present(const u32* surf)
{
    A.real->present(A.real->user, s_map[*surf]);
    F.last_present = now_ns();
    F.st_shown++;
    if (F.trace) fprintf(stderr, "[pass] frame %u at %.3f, camera %.4f, shown %.2f ms, game %.2f ms, period %.2f ms\n", A.presents_done, F.at, F.moved,
                         F.last_present / 1e6, LOAD(&A.present_ns[A.presents_done & 7u]) / 1e6, F.period / 1e6);
    static u64 since; static u32 n;              /* the game's own rate is the "[fps]" line */
    if (!since) since = F.last_present;
    n++;
    if (F.last_present - since >= 5000000000ull) {
        fprintf(stderr, "[shown] %.1f fps\n", n * 1e9 / (double)(F.last_present - since));
        since = F.last_present; n = 0;
    }
}
static u32 fg_quarters(u64 ns) { const u32 q = (u32)((ns * 4u + F.tick - 1u) / F.tick); return q < 4u ? 4u : q; }
/* The output clock. Game frame N stands at t_game on the game's own, smoothed time line and is
 * shown `lag` later; the frames between N-1 and N are the ticks in between. */
static void fg_clocked(u64 from, u64 to, const u32* surf, u64 pub, int steady, int match)
{
    /* When one drawing does not fit a tick, a slower even beat (60, 48, 40, 34, 30 ...) looks better than a scramble for each. */
    const u32 fit = fg_quarters(F.run_ns * 11u / 10u), roomy = fg_quarters(F.run_ns * 13u / 10u);
    if (!F.mul) F.mul = 4;
    if (fit > F.mul) { if (++F.mul_n > 6u) { F.mul = fit; F.mul_n = 0; } }
    else if (roomy < F.mul) { if (++F.mul_n > 30u) { F.mul--; F.mul_n = 0; } }
    else F.mul_n = 0;
    const u64 tick = F.tick * F.mul / 4u;
    F.st_mul += F.mul;
    u64 a = F.t_game, b = a + F.period;
    const s64 err = (s64)(pub - b);
    if (!steady || !a || err > (s64)(2u * F.period) || err < -(s64)(2u * F.period)) { b = pub; a = b - (F.period ? F.period : tick); F.lag = 0; F.out = 0; }
    else b = (u64)((s64)b + err / 6);
    F.t_game = b;
    /* The first tick after N arrives must leave time to draw it. */
    const u64 want = F.period + F.run_ns + F.run_ns / 4u + 2500000ull;
    F.lag = F.lag ? (F.lag * 31u + want) / 32u : want;
    if (!steady || !match || F.period < tick + tick / 12u) {
        fg_run(from, to, 1, 1, 1.0f);
        fg_present(surf);
        F.out = 0; F.st_exact_only++;
        return;
    }
    const u64 end = b + F.lag;
    if (!F.out || F.out + 4u * tick < now_ns() || F.out > end + 2u * tick) {
        const u64 n = now_ns();
        F.out = a + F.lag > n ? a + F.lag : n;
    }
    if (F.out > end + tick / 2u) {               /* the last frame reached past this one */
        fg_run(from, to, 1, 1, 1.0f);
        F.st_skip++;
        return;
    }
    for (int first = 1; ; first = 0) {
        while (F.out + tick <= end && F.out + tick / 2u < now_ns() + F.run_ns) { F.out += tick; F.st_skip++; }
        const int last = F.out + tick > end;
        float t = (float)((double)((s64)(F.out - F.lag) - (s64)a) / (double)(b - a));
        if (!(t > 0.02f)) { t = 0.02f; F.st_clamp++; }
        if (t > 1.0f) { if (t > 1.05f) F.st_clamp++; t = 1.0f; }
        t += F.ahead;
        fg_run(from, to, first, last, t);
        if (now_ns() > F.out + tick / 4u) F.st_late++;
        fg_sleep_until(F.out);
        fg_present(surf);
        F.out += tick;
        if (last) break;
    }
}
/* [from, to) is one whole frame; `last` is its OP_PRESENT record. */
static void fg_show(u64 from, u64 to, const u32* surf)
{
    const u64 t0 = now_ns();
    fg_frame* f = F.f[F.cur];
    u32 k = F.k;
    fg_note_quads(from, to);
    const u32 n = A.presents_done;
    const u64 pub = LOAD(&A.present_ns[n & 7u]), before = LOAD(&A.present_ns[(n - 1u) & 7u]);
    const u64 step = pub > before ? pub - before : 0;
    if (step && step < 200000000ull) F.period = F.period ? (F.period * 7u + step) / 8u : step;
    const int steady = step && step < 200000000ull && F.period;
    const int match = fg_match();
    if (fg_dump.hi) fg_dump_frame(match);
    if (!match && f->n > 200u) F.st_cut++;
    const u64 t1 = now_ns();
    if (F.tick) fg_clocked(from, to, surf, pub, steady, match);
    else {
        if (!match || !steady) k = 1;
        const u64 gap = F.period * 24u / 25u / k;    /* a little short: a late frame catches up */
        u64 due = F.last_present + gap;
        if (due < t1) due = t1;
        if (due > t1 + gap) due = t1 + gap;
        for (u32 i = 1; i <= k; i++) {
            fg_run(from, to, i == 1u, i == k, (float)i / (float)k);
            if (k > 1u) fg_sleep_until(due);
            fg_present(surf);
            due = (F.last_present > due + gap / 2u ? F.last_present : due) + gap;
        }
    }
    STORE(&A.presents_done, A.presents_done + 1u); gate_wake(&A.sync, 1);
    F.cur ^= 1u; fg_frame_reset(F.f[F.cur]);
    F.new_cam = F.new_pal = F.new_obj = 1;
    F.st_frames++; F.st_scan_ns += t1 - t0; F.st_pass_ns += now_ns() - t1;
    if (F.stats && F.st_frames >= (u64)F.stats) {
        const double s = (double)F.st_frames;
        fprintf(stderr, "[between] %.0f frames shown as %llu; %.0f draws, found %.1f%% + %.1f%% by shape, whole-target passes %.0f + %.1f left as they are, %.0f of other views refused; cuts %llu, answered at once %llu; "
                "match %.2f ms, drawing with waits %.2f ms, game frame %.2f ms; one drawing %.2f ms, left out %llu, late %llu, exact only %llu, clamped %llu, ticks %.2f, lag %.1f ms, game held %.2f ms, own buffer %llu; last frame: %u cameras, %u bones, %.1f MB\n", s, (unsigned long long)F.st_shown, F.st_draws / s,
                100.0 * F.st_exact / (F.st_draws ? F.st_draws : 1), 100.0 * F.st_loose / (F.st_draws ? F.st_draws : 1), F.st_flat / s, F.st_odd / s, F.st_view / s,
                (unsigned long long)F.st_cut, (unsigned long long)F.st_direct, F.st_scan_ns / s / 1e6, F.st_pass_ns / s / 1e6, F.period / 1e6,
                F.st_run_ns / 1e6 / (F.st_shown ? F.st_shown : 1), (unsigned long long)F.st_skip, (unsigned long long)F.st_late, (unsigned long long)F.st_exact_only, (unsigned long long)F.st_clamp, F.st_mul / 4.0 / s, F.lag / 1e6, (LOAD(&A.held_ns) - F.st_held) / s / 1e6, (unsigned long long)A.swapped,
                F.f[F.cur ^ 1u]->n_cam, F.f[F.cur ^ 1u]->n_pal, (to - from) / 1e6);
        A.swapped = 0;
        F.st_held = LOAD(&A.held_ns);
        F.st_frames = F.st_shown = F.st_draws = F.st_exact = F.st_loose = F.st_cut = F.st_direct = F.st_scan_ns = F.st_pass_ns = F.st_skip = F.st_run_ns = F.st_late = F.st_exact_only = F.st_clamp = F.st_mul = F.st_flat = F.st_odd = F.st_view = 0;
    }
}
/* PS3RECOMP_FRAME_GEN_STATS: which commands keep frames from being shown in between, in seconds of the
 * game where hardly any [between] line comes. */
static void fg_say_direct(void (*fn)(void*), u64 bytes)
{
    static const struct { void (*fn)(void*); const char* name; } of[] = {
        { NULL, "too long" }, { c_pipe, "pipeline" }, { c_dac, "depth as colour" }, { c_rg16f, "rg16f" }, { c_rb, "readback" },
        { c_color_create, "colour target" }, { c_depth_create, "depth target" }, { c_wait, "wait" }, { c_nop, "flush" }, { c_pipe_release, "pipeline release" } };
    enum { N = sizeof of / sizeof *of };
    static u32 n[N + 1], all; static u64 since;
    if (!F.stats) return;
    u32 i = 0; while (i < N && of[i].fn != fn) i++;
    n[i]++; all++;
    const u64 now = now_ns();
    if (now - since < 2000000000ull) return;
    since = now;
    fprintf(stderr, "[between] shown once, %u frames:", all);
    for (u32 k = 0; k <= N; k++) if (n[k]) fprintf(stderr, " %s %u", k < N ? of[k].name : "other", n[k]);
    fprintf(stderr, "; the last at %u draws, %.1f MB\n", F.f[F.cur]->n, bytes / 1e6);
    memset(n, 0, sizeof n); all = 0;
}
static void* fg_main(void)
{
    u64 done = 0, scan = 0; int direct = 0;
    for (;;) {
        GATE_WAIT(&A.work, SPIN_NS, LOAD(&A.head) != scan);
        const u64 head = LOAD(&A.head);
        while (scan != head) {
            rec_hdr* h = (rec_hdr*)(A.ring + (scan & (RING_BYTES - 1u)));
            void* p = (u8*)h + 16;
            const u32 size = h->size, op = h->op;
            if (!direct && op != OP_PRESENT &&
                (op == OP_CALL || scan + size - done > RING_BYTES / 2u || F.f[F.cur]->n >= N_JOBS / 2u)) {
                fg_run(done, scan, 1, 1, 1.0f);      /* cannot wait for the whole frame */
                done = scan; STORE(&A.tail, done); gate_wake(&A.space, 1);
                direct = 1; F.st_direct++;
                fg_say_direct(op == OP_CALL ? ((rec_call*)p)->fn : NULL, scan + size - done);
            }
            note_display(op, p);
            if (direct) {
                if (op == OP_VSCONST) { F.vs_bytes = ((rec_const*)p)->bytes; memcpy((u8*)F.s_vs + ((rec_const*)p)->lo, (rec_const*)p + 1, ((rec_const*)p)->hi - ((rec_const*)p)->lo); }
                if (op == OP_PSCONST) fg_ps_keep(p);
                run(op, p);
                scan += size; done = scan; STORE(&A.tail, done);
                if (op == OP_PRESENT) {
                    direct = 0; F.last_present = now_ns();
                    F.cur ^= 1u; F.f[F.cur ^ 1u]->valid = 0;   /* nothing to blend with next time */
                    fg_frame_reset(F.f[F.cur]); F.new_cam = F.new_pal = F.new_obj = 1;
                }
                continue;
            }
            scan += size;
            if (op == OP_PRESENT) { fg_show(done, scan, p); done = scan; STORE(&A.tail, done); gate_wake(&A.space, 1); }
            else fg_scan(op, p);
        }
        if (direct) gate_wake(&A.space, 1);
    }
    return NULL;
}
static int fg_init(void)
{
    const char* e = getenv("PS3RECOMP_FRAME_GEN");
    F.k = e ? (u32)atoi(e) : 1u;
    if (F.k < 2u) return 0;
    if (F.k > 4u) { if (F.k < 30u) return 0; F.tick = 1000000000ull / (F.k > 360u ? 360u : F.k); }
    for (u32 i = 0; i < 2u; i++) if (!(F.f[i] = calloc(1, sizeof(fg_frame)))) return 0;
    fg_frame_reset(F.f[0]);
    F.new_cam = F.new_pal = F.new_obj = 1;
    if ((e = getenv("PS3RECOMP_FRAME_GEN_STATS"))) F.stats = atoi(e);
    if ((fg_dump.dir = getenv("PS3RECOMP_FRAME_GEN_DUMP"))) fg_dump.hi = calloc(FG_MAX_DRAWS, 64);
    F.trace = getenv("PS3RECOMP_FRAME_GEN_TRACE") != NULL;
    if ((e = getenv("PS3RECOMP_FRAME_GEN_AHEAD"))) { F.ahead = strtof(e, NULL); if (!(F.ahead > 0)) F.ahead = 0; if (F.ahead > 1) F.ahead = 1; }
    fprintf(stderr, F.tick ? "[between] the window gets %u frames a second\n" : "[between] every game frame is shown as %u\n", F.k);
    return 1;
}
