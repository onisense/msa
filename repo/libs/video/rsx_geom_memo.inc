/* Geometry that has not changed since it was last drawn (part of rsx_draw_engine.c).
 *
 * Roads, houses and cars' bodies are drawn from the same indices and vertices every frame, and several times a frame (each layer
 * of the shadows, depth, colour). Working one out -- indices parsed, repeats folded, every attribute gathered, swapped and widened
 * to float4 -- takes some 10 times as long as a checksum over what it is made of. So the result is kept, and the next draw with
 * the same description and the same checksum gets it as it is. The checksum is taken for every draw, over every byte the result
 * depends on: nobody has to say when memory changes. One exception: what has been the same for GM_STEADY frames is looked at once
 * a frame, not again for every layer, and after GM_STILL frames every other frame (RSX_GEOM_MEMO_ONCE=0: for every draw). If it
 * does change then, it is drawn as it was for one frame. The look itself is a taste of it for what has been steady: a few cache lines
 * from each stretch, and all of it every GM_WHOLE to 2 GM_WHOLE frames (RSX_GEOM_MEMO_TASTE=0: always all of it). Memory given to
 * something else differs everywhere, so the taste tells at once; a dent in a car's body may come that much later.
 *
 * Kept only from the second time the same content is seen: what the game writes anew each frame never repeats, and after four
 * changes in a row such a draw is not even looked at for a while.
 *
 * RSX_GEOM_MEMO=0: off. =2: build every kept one again as well and compare. RSX_GEOM_MEMO_MB=<n>: how much to keep (384).
 * RSX_GEOM_MEMO_STAT=<frames>: how it goes. RSX_GEOM_MEMO_TURNS=<s>: on and off in turns (off while CLOCK_MONOTONIC / s is odd). */
#include <pthread.h>

#define GM_SHARDS 64u
#define GM_CHAINS 512u
#define GM_STEADY 60u
#define GM_STILL  240u
#define GM_WHOLE  6u
#define GM_SMALL  36u                              /* fewer references than this: not worth it */
typedef struct { u32 location, offset, bytes; } gm_range;
typedef struct {                                   /* all of it is compared, so all of it is set (memset first) */
    u32 primitive, rebuild, base_index, restart_en, restart_val;
    u32 first, count, indexed, ia_offset, ia_location, ia_u32;
    u32 layout_mask, layout_stride, divider_mask, base_offset, n_attr;
    struct { u32 attr, type, size, stride, frequency, location, offset, elem; } a[RSX_DSP_NUM_VERTEX_ATTR];
} gm_key;
typedef struct geom_memo {
    struct geom_memo* next;
    u64 key_hash, src_hash;
    gm_key key; u32 key_bytes;
    gm_range src[RSX_DSP_NUM_VERTEX_ATTR]; u32 n_src;
    u8* verts; u64 verts_cap; u32* indices; u64 indices_cap; u32 uploaded, n_index;
    u32 refs, used, changes, rest_until;
    u64 taste; u32 whole;                          /* checksum of the samples; frame of the last look at all of it */
    u32 born, looked; u64 const_hash;              /* frames: made, last found unchanged; attributes that are constants */
    u32 home[3];                                   /* where the GPU has it (rsx_geom_memo_home) */
} geom_memo;
u32* rsx_geom_memo_home(void* p) { return ((geom_memo*)p)->home; }
static struct { pthread_mutex_t mu; geom_memo* chain[GM_CHAINS]; u32 swept; } s_gm[GM_SHARDS];
static struct { int mode, once, taste; u32 stat; u64 turns, limit; } s_gm_set = { -1, 1, 1, 0, 0, 0 };
extern int ps3_try(int) __attribute__((weak));     /* spu_channels.c */
static u64 s_gm_bytes;                             /* kept vertices and indices */
static struct { u64 draws, small, fresh, changed, resting, hits, kept, wrong, hashed, saved, no, once; } s_gm_n;
#define GM_ADD(field, n) do { if (s_gm_set.stat) __atomic_add_fetch(&s_gm_n.field, (u64)(n), __ATOMIC_RELAXED); } while (0)

static void gm_setup(void)
{
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&once);
    if (s_gm_set.mode < 0) {
        const char* e = getenv("RSX_GEOM_MEMO_MB"); s_gm_set.limit = (u64)(e && *e ? atoi(e) : 384) << 20;
        e = getenv("RSX_GEOM_MEMO_STAT"); s_gm_set.stat = e ? (u32)atoi(e) : 0;
        e = getenv("RSX_GEOM_MEMO_TURNS"); s_gm_set.turns = e ? (u64)(atof(e) * 1e9) : 0;
        for (u32 i = 0; i < GM_SHARDS; i++) pthread_mutex_init(&s_gm[i].mu, NULL);
        e = getenv("RSX_GEOM_MEMO_ONCE"); s_gm_set.once = !e || !*e || atoi(e);
        e = getenv("RSX_GEOM_MEMO_TASTE"); s_gm_set.taste = !e || !*e || atoi(e);
        e = getenv("RSX_GEOM_MEMO");
        __atomic_store_n(&s_gm_set.mode, e && *e ? atoi(e) : 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&once);
}

/* 64 bits over any bytes: 48 at a time through three multiplications (the scheme of wyhash). */
static inline u64 gm_mix(u64 a, u64 b) { const unsigned __int128 m = (unsigned __int128)a * b; return (u64)m ^ (u64)(m >> 64); }
static inline u64 gm_r8(const u8* p) { u64 v; memcpy(&v, p, 8); return v; }
static u64 gm_hash(const u8* p, u64 n, u64 seed)
{
    const u64 k0 = 0xa0761d6478bd642full, k1 = 0xe7037ed1a0b428dbull, k2 = 0x8ebc6af09c88c6e3ull, k3 = 0x589965cc75374cc3ull;
    u64 a = seed ^ k0, b = seed + k2, c = seed ^ k3; const u64 len = n;
    for (; n >= 48; p += 48, n -= 48) {
        a = gm_mix(gm_r8(p) ^ k1, gm_r8(p + 8) ^ a);
        b = gm_mix(gm_r8(p + 16) ^ k2, gm_r8(p + 24) ^ b);
        c = gm_mix(gm_r8(p + 32) ^ k3, gm_r8(p + 40) ^ c);
    }
    a ^= b ^ c;
    for (; n >= 16; p += 16, n -= 16) a = gm_mix(gm_r8(p) ^ k1, gm_r8(p + 8) ^ a);
    if (n) { u8 t[16] = {0}; memcpy(t, p, n); a = gm_mix(gm_r8(t) ^ k2, gm_r8(t + 8) ^ a); }
    return gm_mix(a ^ k1, len ^ k0);
}

static void gm_free(geom_memo* m)
{
    if (m->verts) __atomic_sub_fetch(&s_gm_bytes, m->verts_cap + m->indices_cap, __ATOMIC_RELAXED);
    rsx_geom_room_put((void**)&m->verts, &m->verts_cap);
    rsx_geom_room_put((void**)&m->indices, &m->indices_cap);
    free(m);
}
void rsx_geom_memo_drop(void* p)
{
    geom_memo* m = (geom_memo*)p;
    if (m && !__atomic_sub_fetch(&m->refs, 1u, __ATOMIC_ACQ_REL)) gm_free(m);
}

/* One range of references, from arrays or from one stretch of indices; everything read from memory. */
static int gm_describe(const rsx_geom_job* J, gm_key* k, u32* bytes)
{
    const rsx_geom_batch* b = J->n_idx ? J->idx : J->arr;
    const u32 n = J->n_idx ? J->n_idx : J->n_arr;
    if ((J->n_idx && J->n_arr) || !n || J->plan.inline_data || !J->plan.guest_ptr) return 0;
    u32 count = b[0].count;
    for (u32 i = 1; i < n; i++) {
        if (b[i].first != b[0].first + count) return 0;
        count += b[i].count;
    }
    if (count < GM_SMALL) return 0;
    memset(k, 0, sizeof *k);
    k->primitive = J->primitive; k->rebuild = (u32)J->rebuild;
    k->first = b[0].first; k->count = count; k->indexed = J->n_idx != 0;
    if (k->indexed) {
        k->base_index = J->base_index; k->restart_en = J->restart_en != 0; k->restart_val = k->restart_en ? J->restart_val : 0;
        k->ia_offset = J->ia.offset; k->ia_location = J->ia.location != 0; k->ia_u32 = J->ia.is_u32 != 0;
    }
    else if (n > 1) k->restart_val = n;             /* repeats are folded only when there are several arrays */
    k->layout_mask = J->layout.mask; k->layout_stride = J->layout.stride;
    k->divider_mask = J->plan.divider_mask; k->base_offset = J->plan.base_offset; k->n_attr = J->layout.count;
    for (u32 s = 0; s < J->layout.count; s++) {
        const u32 at = J->layout.attrs[s]; const rsx_vertex_fetch_attr* f = &J->plan.attr[at];
        k->a[s].attr = at;
        if (!f->desc.type || !f->desc.size) continue;      /* a constant: in the checksum */
        k->a[s].type = f->desc.type; k->a[s].size = f->desc.size; k->a[s].stride = f->stride; k->a[s].frequency = f->desc.frequency;
        k->a[s].location = f->desc.location; k->a[s].offset = f->desc.offset; k->a[s].elem = f->elem_size;
    }
    *bytes = (u32)(offsetof(gm_key, a) + J->layout.count * sizeof k->a[0]);
    return 1;
}
static u64 gm_constants(const rsx_geom_job* J)
{
    u64 h = 0x9E3779B97F4A7C15ull;
    for (u32 s = 0; s < J->layout.count; s++) {
        const rsx_vertex_fetch_attr* f = &J->plan.attr[J->layout.attrs[s]];
        if (!f->desc.type || !f->desc.size) h = gm_hash((const u8*)f->default_value, 16, h);
    }
    return h;
}
/* Checksum of constants, indices and the vertex ranges in `m`. 0: something cannot be read. */
static int gm_source(const rsx_geom_job* J, const gm_key* k, const gm_range* src, u32 n_src, u64* out)
{
    u64 h = gm_constants(J), all = 0;
    if (k->indexed) {
        const u32 esz = k->ia_u32 ? 4u : 2u; const u64 start = (u64)k->ia_offset + (u64)k->first * esz, bytes = (u64)k->count * esz;
        const u8* p = start + bytes <= 0x100000000ull ? eng_guest_ptr(NULL, k->ia_location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL, (u32)start, (u32)bytes) : NULL;
        if (!p) return 0;
        h = gm_hash(p, bytes, h); all += bytes;
    }
    for (u32 i = 0; i < n_src; i++) {
        const u8* p = J->plan.guest_ptr(J->plan.guest_user, src[i].location, src[i].offset, src[i].bytes);
        if (!p) return 0;
        h = gm_hash(p, src[i].bytes, h); all += src[i].bytes;
    }
    GM_ADD(hashed, all);
    *out = h;
    return 1;
}
/* A checksum of five short samples of each stretch (all of a short one). */
static u64 gm_sip(const u8* p, u64 n, u64 h)
{
    if (n <= 384u) return gm_hash(p, n, h);
    for (u32 i = 0; i < 5u; i++) h = gm_hash(p + ((n - 64u) * i / 4u & ~15ull), 64, h);
    return h;
}
static int gm_taste(const rsx_geom_job* J, const gm_key* k, const gm_range* src, u32 n_src, u64* out)
{
    u64 h = gm_constants(J);
    if (k->indexed) {
        const u32 esz = k->ia_u32 ? 4u : 2u; const u64 start = (u64)k->ia_offset + (u64)k->first * esz, bytes = (u64)k->count * esz;
        const u8* p = start + bytes <= 0x100000000ull ? eng_guest_ptr(NULL, k->ia_location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL, (u32)start, (u32)bytes) : NULL;
        if (!p) return 0;
        h = gm_sip(p, bytes, h);
    }
    for (u32 i = 0; i < n_src; i++) {
        const u8* p = J->plan.guest_ptr(J->plan.guest_user, src[i].location, src[i].offset, src[i].bytes);
        if (!p) return 0;
        h = gm_sip(p, src[i].bytes, h);
    }
    *out = h;
    return 1;
}
/* After a build: the stretches of memory the vertices came from, joined where they touch. */
static u32 gm_ranges(const rsx_geom_job* J, gm_range* r)
{
    u32 n = 0; u64 all = 0;
    for (u32 s = 0; s < J->layout.count; s++) {
        const rsx_vertex_fetch_attr* f = &J->plan.attr[J->layout.attrs[s]];
        if (!f->desc.type || !f->desc.size) continue;
        if (!f->stable_base) return 0;
        const u64 start = (u64)rsx_dsp_resolve_vertex_offset(J->plan.base_offset, f->desc.offset) + (u64)f->stable_first * f->stride;
        gm_range x = { f->desc.location, (u32)start, (f->stable_last - f->stable_first) * f->stride + f->elem_size };
        for (u32 i = 0; i < n;) {                   /* swallow what it overlaps or nearly touches */
            const gm_range y = r[i];
            if (y.location == x.location && (u64)y.offset <= (u64)x.offset + x.bytes + 32u && (u64)x.offset <= (u64)y.offset + y.bytes + 32u) {
                const u32 a = y.offset < x.offset ? y.offset : x.offset;
                const u64 ye = (u64)y.offset + y.bytes, xe = (u64)x.offset + x.bytes;
                x.bytes = (u32)((ye > xe ? ye : xe) - a); x.offset = a; r[i] = r[--n]; i = 0;
            } else i++;
        }
        r[n++] = x;
    }
    for (u32 i = 0; i < n; i++) all += r[i].bytes;
    return n && all <= 4096u + 2ull * J->uploaded * J->layout.stride ? n : 0;      /* a few vertices scattered over a lot of memory: no */
}
static void gm_say(u32 frame)
{
    static u32 said; const u32 was = __atomic_load_n(&said, __ATOMIC_RELAXED);
    if (frame - was < s_gm_set.stat || !__atomic_compare_exchange_n(&said, &(u32){ was }, frame, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    const double f = was ? frame - was : 1;
    u64 v[sizeof s_gm_n / 8]; for (u32 i = 0; i < sizeof v / 8; i++) v[i] = __atomic_exchange_n((u64*)&s_gm_n + i, 0, __ATOMIC_RELAXED);
    fprintf(stderr, "[geom] %u: a frame: %.0f draws, %.0f small or odd, %.0f new, %.0f changed, %.0f resting, %.0f as before, %.0f kept, %.0f cannot; checksums over %.1f MB, %.0f without one, %.1f MB not built; %llu MB kept, %llu wrong\n",
            frame, v[0] / f, v[1] / f, v[2] / f, v[3] / f, v[4] / f, v[5] / f, v[6] / f, v[10] / f, v[8] / f / 1e6, v[11] / f, v[9] / f / 1e6,
            (unsigned long long)(__atomic_load_n(&s_gm_bytes, __ATOMIC_RELAXED) >> 20), (unsigned long long)v[7]);
}

static void geom_build(rsx_geom_job* J);
/* Build the job's geometry, or take it from before. */
static void geom_run_memo(rsx_geom_job* J)
{
    const u32 now = g.frames;
    gm_key k; u32 kb; u64 src = 0;
    GM_ADD(draws, 1);
    if (s_gm_set.stat) gm_say(now);
    if (s_gm_set.turns) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); if (((u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec) / s_gm_set.turns & 1u) { geom_build(J); return; } }
    if (!gm_describe(J, &k, &kb)) { GM_ADD(small, 1); geom_build(J); return; }
    const u64 kh = gm_hash((const u8*)&k, kb, 0);
    __typeof__(s_gm[0])* sh = &s_gm[kh % GM_SHARDS]; geom_memo** head = &sh->chain[(kh >> 8) % GM_CHAINS];
    geom_memo* m, *dead = NULL; int rest = 0;
    pthread_mutex_lock(&sh->mu);
    if (now - sh->swept >= 32u) {                   /* what has not been drawn for a while goes */
        const u32 age = __atomic_load_n(&s_gm_bytes, __ATOMIC_RELAXED) > s_gm_set.limit / 8u * 7u ? 30u : 240u;
        sh->swept = now;
        for (u32 c = 0; c < GM_CHAINS; c++)
            for (geom_memo** p = &sh->chain[c]; (m = *p);) {
                if (now - m->used > age) { *p = m->next; m->next = dead; dead = m; } else p = &m->next;
            }
    }
    for (m = *head; m; m = m->next) if (m->key_hash == kh && m->key_bytes == kb && !memcmp(&m->key, &k, kb)) break;
    if (m) { m->used = now; if ((s32)(m->rest_until - now) > 0) rest = 1; else __atomic_add_fetch(&m->refs, 1u, __ATOMIC_RELAXED); }
    pthread_mutex_unlock(&sh->mu);
    while (dead) { geom_memo* const d = dead; dead = d->next; rsx_geom_memo_drop(d); }
    if (rest) { GM_ADD(resting, 1); geom_build(J); return; }

    /* The entry's ranges and sums never change: another content is another entry. */
    const int seen = m && m->verts && s_gm_set.once && now - m->born >= GM_STEADY &&
                     now - __atomic_load_n(&m->looked, __ATOMIC_RELAXED) <= (now - m->born >= GM_STILL) &&
                     gm_constants(J) == m->const_hash;
    u64 sip;
    const int sipped = !seen && m && m->verts && s_gm_set.once && s_gm_set.taste && now - m->born >= GM_STEADY &&
                       now - __atomic_load_n(&m->whole, __ATOMIC_RELAXED) < GM_WHOLE + (u32)(kh >> 40) % GM_WHOLE &&
                       (!ps3_try || ps3_try(5)) && gm_taste(J, &k, m->src, m->n_src, &sip) && sip == m->taste;
    const int same = seen || sipped || (m && gm_source(J, &k, m->src, m->n_src, &src) && src == m->src_hash);
    if (same && !seen && !sipped) __atomic_store_n(&m->whole, now, __ATOMIC_RELAXED);
    if (seen) GM_ADD(once, 1);
    else if (same) __atomic_store_n(&m->looked, now, __ATOMIC_RELAXED);
    if (same && m->verts) {
        if (s_gm_set.mode == 2) {
            geom_build(J);
            if (!J->ok || J->uploaded != m->uploaded || J->n_index != m->n_index || memcmp(J->verts, m->verts, (size_t)m->uploaded * J->layout.stride) ||
                (m->n_index && memcmp(J->indices, m->indices, (size_t)m->n_index * 4u))) GM_ADD(wrong, 1);
            u64 ic = (u64)J->index_cap * 4u;
            rsx_geom_room_put((void**)&J->verts, &J->verts_cap); rsx_geom_room_put((void**)&J->indices, &ic);
        }
        J->memo = m; J->verts = m->verts; J->indices = m->indices; J->uploaded = m->uploaded; J->n_index = m->n_index;
        J->verts_cap = 0; J->index_cap = 0; J->ok = 1;
        GM_ADD(hits, 1); GM_ADD(saved, (u64)m->uploaded * J->layout.stride);
        return;
    }
    const u32 changes = m && !same ? m->changes + 1u : 0;
    geom_build(J);
    geom_memo* e = J->ok ? (geom_memo*)calloc(1, sizeof *e) : NULL;
    if (e) {
        e->key = k; e->key_bytes = kb; e->key_hash = kh; e->used = now; e->refs = 1; e->changes = changes;
        e->born = now; e->looked = now - 1u; e->const_hash = gm_constants(J);
        if (changes >= 4u) { e->rest_until = now + 60u; e->changes = 2; }
        e->n_src = gm_ranges(J, e->src);
        e->whole = now;
        if (!e->n_src || !gm_source(J, &k, e->src, e->n_src, &e->src_hash) || !gm_taste(J, &k, e->src, e->n_src, &e->taste)) { GM_ADD(no, 1); e->rest_until = now + 120u; }
        else if (same && src == e->src_hash && __atomic_load_n(&s_gm_bytes, __ATOMIC_RELAXED) < s_gm_set.limit) {
            /* the second time: keep it, and lend it to this draw like to any other */
            e->verts = J->verts; e->verts_cap = J->verts_cap; e->uploaded = J->uploaded; e->n_index = J->n_index;
            e->indices = J->indices; e->indices_cap = (u64)J->index_cap * 4u;
            if (!e->n_index) { u64 ic = e->indices_cap; rsx_geom_room_put((void**)&e->indices, &ic); e->indices_cap = 0; J->indices = NULL; }
            J->verts_cap = 0; J->index_cap = 0; J->memo = e; e->refs = 2;
            __atomic_add_fetch(&s_gm_bytes, e->verts_cap + e->indices_cap, __ATOMIC_RELAXED);
            GM_ADD(kept, 1);
        }
        if (m) { if (!same) GM_ADD(changed, 1); } else GM_ADD(fresh, 1);
        /* In place of the one looked up (and of any another thread has put there since). */
        geom_memo* gone = NULL;
        pthread_mutex_lock(&sh->mu);
        for (geom_memo** p = head; *p; p = &(*p)->next)
            if ((*p)->key_hash == kh && (*p)->key_bytes == kb && !memcmp(&(*p)->key, &k, kb)) { gone = *p; *p = gone->next; break; }
        e->next = *head; *head = e;
        pthread_mutex_unlock(&sh->mu);
        rsx_geom_memo_drop(gone);
    }
    rsx_geom_memo_drop(m);
}
