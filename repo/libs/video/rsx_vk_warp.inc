/* Frames in between made from the finished picture (MotorStorm port). Included by rsx_vulkan_backend.c only.
 *
 * The game's thread leaves each finished frame in a slot: the scene without the HUD, its depth, the object every
 * pixel belongs to (stencil), the HUD on black and on white, and how the camera and the objects moved since the
 * frame before. A thread of its own shows the newest slot that is complete at every tick of the screen's clock,
 * moved on to that moment by one compute pass (vulkan/rsx_vk_warp.comp). The game waits for none of it, and a
 * picture is never held back to have two to go between. It has a queue of its own where the card offers one. */

#define VW_SLOTS 5u
#define VW_IDS   256u
typedef struct {
    vk_image color, ds; VkImageView id_view; u32 cw, ch, dw, dh; VkFormat dfmt;
    u32 layer[2];                                   /* engine objects: the HUD on black and on white */
    VkFence fence;
    int state;                                      /* 0 free, 1 being filled, 2 handed over */
    int scene; u64 t, last_tick, no; u32 ring; /* when it was complete; the last tick that read it, 0: nothing does; its number; the ring place of that tick */
    rsx_be_warp w; float was[VW_IDS][16];
} vw_slot;

static struct {
    int on, want, stop;
    u64 step;                                       /* ns between ticks */
    pthread_t thread; pthread_mutex_t mu;
    vw_slot s[VW_SLOTS]; int fill, cur; u64 next_no;
    VkQueue queue; vw_slot none; VkImageView none_id;
    VkSampler smp; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; VkDescriptorPool pool;
    struct { VkDescriptorSet set; vk_buffer ub, cells; VkDeviceSize n_cells; vk_image out; u32 w, h; } r[VK_PRES_RING];
    u64 ring_tick[VK_PRES_RING];                    /* the tick that used a place of the ring last */
    u64 tick, t_grid, period, lag; int resized, unseen;
    int dump_n; u32 dump_i; char dump_dir[400], dump_gate[400]; vk_buffer dump; int dump_wait;
    float at;                                       /* PS3RECOMP_WARP_AT: always this far on (tests); -9: by the clock */
    u64 st_t, st_show, st_new, st_late, st_drop, st_plain, st_gap; double st_s; u64 st_prev;
    int stats;
} VW = { .fill = -1, .cur = -1, .mu = PTHREAD_MUTEX_INITIALIZER, .at = -9.0f };

/* Decided before the first pipeline is made: they write the object's number into the stencil. */
static int vw_want(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("PS3RECOMP_FRAME_GEN"), *w = getenv("PS3RECOMP_FRAME_GEN_WARP");
        v = e && atoi(e) >= 30 && !(w && *w == '0') && !(getenv("RSX_ASYNC") && *getenv("RSX_ASYNC") == '0');
    }
    return v;
}
static int vw_running(void) { return VW.on; }
static int vw_numbers(void) { return vw_want() || aa_mode() == AA_FSR; }        /* do the scene's draws write their object's number? */
static int vw_tagged(const rsx_be_render_state* rs, u32 rt_count)
{
    return rt_count > 1u && rs->depth_test && !rs->stencil_enable && !rs->blend_enable && vw_numbers();     /* a decal goes with what it lies on */
}
static u64 vw_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }

/* ---- the game's side ------------------------------------------------------ */

static void vk_eng_warp_tag(void* user, u32 id) { (void)user; s_e2.tag = id; }

/* A slot nothing reads any more. */
static int vw_take(void)
{
    int got = -1;
    pthread_mutex_lock(&VW.mu);
    if (VW.fill >= 0) got = VW.fill;
    else {
        for (u32 i = 0; i < VW_SLOTS && got < 0; i++)
            if (!VW.s[i].state && !__atomic_load_n(&VW.s[i].last_tick, __ATOMIC_ACQUIRE)) got = (int)i;
        if (got >= 0) VW.s[got].state = 1; else VW.st_drop++;
        VW.fill = got;
    }
    pthread_mutex_unlock(&VW.mu);
    return got;
}
/* Images and layers of a slot as large as wanted. Only the thread that fills it makes them. */
static int vw_color_size(vw_slot* s, u32 w, u32 h)
{
    if (s->color.img && s->cw == w && s->ch == h) return 1;
    if (s->color.img) vk_destroy_image(&s->color);
    memset(&s->color, 0, sizeof s->color); s->cw = s->ch = 0;
    if (vk_create_image(&s->color, VK_FORMAT_R8G8B8A8_UNORM, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) { vk_destroy_image(&s->color); return 0; }
    s->cw = w; s->ch = h;
    vk_barrier_image(s->color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    return 1;
}
static int vw_depth_size(vw_slot* s, u32 w, u32 h)
{
    if (s->ds.img && s->dw == w && s->dh == h) return 1;
    if (s->id_view) { pvkDestroyImageView(s_vk.device, s->id_view, NULL); s->id_view = VK_NULL_HANDLE; }
    if (s->ds.img) vk_destroy_image(&s->ds);
    memset(&s->ds, 0, sizeof s->ds); s->dw = s->dh = 0;
    /* vk_create_image's own view covers both aspects and cannot be sampled: one for each beside it. */
    if (vk_create_image(&s->ds, s_vk.depth_format, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, s_vk.depth_aspect)) { vk_destroy_image(&s->ds); return 0; }
    VkImageViewCreateInfo v = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->ds.img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_vk.depth_format,
                                .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
    if (pvkCreateImageView(s_vk.device, &v, NULL, &s->ds.dview) != VK_SUCCESS) return 0;
    v.subresourceRange.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    if (pvkCreateImageView(s_vk.device, &v, NULL, &s->id_view) != VK_SUCCESS) return 0;
    s->dw = w; s->dh = h;
    vk_barrier_image(s->ds.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    return 1;
}
static void vw_copy(VkImage from, VkImage to, VkImageAspectFlags a, u32 w, u32 h)
{
    const VkImageCopy c = { .srcSubresource = { a, 0, 0, 1 }, .dstSubresource = { a, 0, 0, 1 }, .extent = { w, h, 1 } };
    pvkCmdCopyImage(s_vk.cmd, from, VK_IMAGE_LAYOUT_GENERAL, to, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}
static int vk_eng_warp_scene(void* user, u32 color, u32 depth, const rsx_be_warp* w, u32 layer[2])
{
    vk_eng_obj *C = vk_eng_get(color, VK_ENG_COLOR), *D = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!VW.on || !C || !D || C->fmt != VK_FORMAT_R8G8B8A8_UNORM || !vk_eb_active()) return 0;
    const int i = vw_take();
    if (i < 0) return 0;
    vw_slot* s = &VW.s[i];
    const u32 cw = RX(C->one, C->w), ch = RY(C->one, C->h);
    for (u32 k = 0; k < 2u; k++) {
        vk_eng_obj* o = s->layer[k] ? vk_eng_get(s->layer[k], VK_ENG_COLOR) : NULL;
        if (o && (o->w != C->w || o->h != C->h)) { vk_eng_release(user, s->layer[k]); o = NULL; }
        if (!o) s->layer[k] = vk_eng_color_target_create(user, RSX_BE_FMT_R8G8B8A8, C->w, C->h, NULL, 0);
        if (!s->layer[k]) return 0;
        const float v = k ? 1.0f : 0.0f, c[4] = { v, v, v, v };
        vk_eng_clear_color(user, s->layer[k], c);
        layer[k] = s->layer[k];
    }
    vk_wide_sides(color);
    C = vk_eng_get(color, VK_ENG_COLOR); D = vk_eng_get(depth, VK_ENG_DEPTH);
    const u32 dw = RX(D->one, D->w), dh = D->rows;
    if (!s_eb_pending && vk_begin()) return 0;
    vk_rp_close();
    if (!vw_color_size(s, cw, ch) || !vw_depth_size(s, dw, dh)) return 0;
    vk_cmd_after_everything(s_vk.cmd);
    vk_gt_mark("warp copy", C->w, C->h, 0);
    vw_copy(C->im.img, s->color.img, VK_IMAGE_ASPECT_COLOR_BIT, cw, ch);
    vw_copy(D->im.img, s->ds.img, s_vk.depth_aspect, dw, dh);
    vk_cmd_after_everything(s_vk.cmd);
    vk_eb_recorded();
    s->w = *w; s->w.was = s->was;
    if (s->w.ids > VW_IDS) s->w.ids = VW_IDS;
    memcpy(s->was, w->was, s->w.ids * sizeof s->was[0]);
    /* guest pixels -> this image's texels */
    const float kx = (float)RX(D->one, D->w) / (float)D->w, ky = (float)RY(D->one, D->h) / (float)D->h;
    for (u32 k = 0; k < 4u; k++) { s->w.viewport[k] *= k & 1u ? ky : kx; s->w.src[k] *= k & 1u ? ky : kx; }
    for (u32 k = 0; k < 4u; k++) s->w.dst[k] /= (float)(k & 1u ? C->h : C->w);
    if (C->one == VK_CANVAS && s_wide_filled != color) {        /* a wide screen, no race: the scene stands in the middle */
        const float n = (float)s_wide_den / (float)s_wide_num;
        s->w.dst[0] = 0.5f + (s->w.dst[0] - 0.5f) * n; s->w.dst[2] *= n;
    }
    return 1;
}
/* PS3RECOMP_WARP_SLOTS=@<file>:<count>:<dir>: once <file> exists, what the next frames left in their slots, for a look
 * without the game: <dir>/s<n>.bin = 16 words (magic, colour w h, depth w h, ids, still), clip, view, view_was, viewport, src,
 * dst, was[ids]; then colour, black, white (RGBA8), depth (32F) and object numbers (8). */
static void vw_dump_slot(vw_slot* s)
{
    static int left = -1; static char gate[400], dir[400]; static u32 no;
    if (left < 0) { const char* e = getenv("PS3RECOMP_WARP_SLOTS"); if (!e || sscanf(e, "@%399[^:]:%d:%399s", gate, &left, dir) != 3) left = 0; }
    if (!left) return;
    if (gate[0]) { FILE* g = fopen(gate, "rb"); if (!g) return; fclose(g); gate[0] = 0; }
    left--;
    const u32 cn = s->cw * s->ch * 4u, dn = s->dw * s->dh;
    vk_buffer b; memset(&b, 0, sizeof b);
    vk_eng_flush();
    if (vk_create_host_buffer(&b, (VkDeviceSize)cn * 3u + dn * 5u, VK_BUFFER_USAGE_TRANSFER_DST_BIT) || vk_begin()) return;
    const VkImage im[5] = { s->color.img, s_eobj[s->layer[0]].im.img, s_eobj[s->layer[1]].im.img, s->ds.img, s->ds.img };
    VkDeviceSize at = 0;
    for (u32 k = 0; k < 5u; k++) {
        const VkBufferImageCopy c = { .bufferOffset = at, .imageSubresource = { k < 3u ? VK_IMAGE_ASPECT_COLOR_BIT : k == 3u ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
                                      .imageExtent = { k < 3u ? s->cw : s->dw, k < 3u ? s->ch : s->dh, 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, im[k], VK_IMAGE_LAYOUT_GENERAL, b.buf, 1, &c);
        at += k < 3u ? cn : k == 3u ? dn * 4u : dn;
    }
    vk_submit_and_wait(); vk_invalidate(&b);
    char name[480]; snprintf(name, sizeof name, "%s/s%03u.bin", dir, no++);
    FILE* f = fopen(name, "wb");
    if (f) {
        const u32 h[16] = { 0x54524157u, s->cw, s->ch, s->dw, s->dh, s->w.ids, (u32)s->w.still };
        fwrite(h, 64, 1, f); fwrite(s->w.clip, 64, 1, f); fwrite(s->w.view, 64, 1, f); fwrite(s->w.view_was, 64, 1, f);
        fwrite(s->w.viewport, 16, 1, f); fwrite(s->w.src, 16, 1, f); fwrite(s->w.dst, 16, 1, f); fwrite(s->was, 64, s->w.ids, f);
        fwrite(b.ptr, 1, (size_t)at, f); fclose(f);
    }
    vk_destroy_buffer(&b);
}
static void vk_eng_warp_publish(void* user, u32 surface, int scene, u64 ns)
{
    vk_gt_picture();
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    const int i = o && o->fmt == VK_FORMAT_R8G8B8A8_UNORM && vk_eb_active() ? vw_take() : -1;
    vk_wide_sides(surface); s_wide_filled = 0;
    vw_slot* s = i < 0 ? NULL : &VW.s[i];
    if (s && !scene) {
        const u32 w = RX(o->one, o->w), h = RY(o->one, o->h);
        if ((!s_eb_pending && vk_begin())) s = NULL;
        else {
            vk_rp_close();
            if (!vw_color_size(s, w, h)) s = NULL;
            else {
                vk_cmd_after_everything(s_vk.cmd);
                vw_copy(o->im.img, s->color.img, VK_IMAGE_ASPECT_COLOR_BIT, w, h);
                vk_cmd_after_everything(s_vk.cmd);
                vk_eb_recorded();
            }
        }
    }
    vk_eng_next();
    if (s && scene) vw_dump_slot(s);
    if (s) {
        const VkSubmitInfo none = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
        s->scene = scene; s->t = ns; s->last_tick = 0;
        pvkResetFences(s_vk.device, 1, &s->fence);
        const int ok = vk_queue_submit(&none, s->fence) == VK_SUCCESS;
        pthread_mutex_lock(&VW.mu);
        s->no = ++VW.next_no; s->state = ok ? 2 : 0; VW.fill = -1;
        pthread_mutex_unlock(&VW.mu);
    }
    vk_lanes_poll();
    /* What the present does beside showing the picture: the dump, the counters. */
    s_vk.presented++;                               /* present_mu belongs to the screen's thread, which may wait in it */
    bench_shown();
    s_g.last_draws = s_g.draws; s_g.draws = 0;
}

/* ---- matrices ------------------------------------------------------------- */

static void vw_mul(double* o, const double* a, const double* b)     /* row vectors: first a, then b */
{
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        double v = 0; for (int k = 0; k < 4; k++) v += a[i * 4 + k] * b[k * 4 + j];
        o[i * 4 + j] = v;
    }
}
static int vw_inv(double* o, const double* m)
{
    double a[4][8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m[i * 4 + j] : j - 4 == i;
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-12) return 0;
        if (p != c) for (int j = 0; j < 8; j++) { const double t = a[p][j]; a[p][j] = a[c][j]; a[c][j] = t; }
        const double q = 1.0 / a[c][c];
        for (int j = 0; j < 8; j++) a[c][j] *= q;
        for (int r = 0; r < 4; r++) if (r != c && a[r][c] != 0) { const double t = a[r][c]; for (int j = 0; j < 8; j++) a[r][j] -= t * a[c][j]; }
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) o[i * 4 + j] = a[i][j + 4];
    return 1;
}
static void vw_wide(double* o, const float* m) { for (int i = 0; i < 16; i++) o[i] = m[i]; }
/* For every object: clip of this frame -> clip `t` frames on. In the camera's axes every point goes on in a straight line. */
static int vw_matrices(const rsx_be_warp* s, double t, float (*out)[16])
{
    double clip[16], back[16], v[16], vw[16], iv[16], a[16], b[16], c[16];
    vw_wide(clip, s->clip); vw_wide(v, s->view); vw_wide(vw, s->view_was);
    if (!vw_inv(back, clip) || !vw_inv(iv, v)) return 0;
    for (u32 i = 0; i < s->ids; i++) {
        double was[16]; vw_wide(was, s->was[i]);
        vw_mul(a, was, vw);
        for (int k = 0; k < 16; k++) b[k] = (1.0 + t) * v[k] - t * a[k];
        vw_mul(a, b, iv); vw_mul(c, a, clip); vw_mul(a, back, c);
        for (int k = 0; k < 16; k++) out[i][k] = (float)a[k];
    }
    for (u32 i = s->ids; i < VW_IDS; i++) memcpy(out[i], out[0], sizeof out[0]);
    return 1;
}

/* ---- the screen's side ---------------------------------------------------- */

static int vw_ring_ready(u32 k)
{
    const u32 w = s_vk.sc_extent.width, h = s_vk.sc_extent.height;
    if (VW.r[k].out.img && VW.r[k].w == w && VW.r[k].h == h) return 1;
    if (VW.r[k].out.img) vk_destroy_image_idle(&VW.r[k].out);    /* its picture is through: the caller waited */
    memset(&VW.r[k].out, 0, sizeof VW.r[k].out);
    if (vk_create_image(&VW.r[k].out, VK_FORMAT_R8G8B8A8_UNORM, w, h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) { vk_destroy_image_idle(&VW.r[k].out); return 0; }
    VW.r[k].w = w; VW.r[k].h = h;
    return -1;                                      /* new: its layout is still undefined */
}
/* The newest complete slot; the ones before it go back. */
static int vw_newest(int* fresh)
{
    pthread_mutex_lock(&VW.mu);
    int best = -1;
    /* A slot is free as soon as the card is through with the picture made from it: with few pictures a second it must not wait for whole turns of the ring. */
    for (u32 i = 0; i < VW_SLOTS; i++)
        if (VW.s[i].last_tick && (VW.ring_tick[VW.s[i].ring] != VW.s[i].last_tick ||
                                  pvkWaitForFences(s_vk.device, 1, &s_vk.win_fence[VW.s[i].ring], VK_TRUE, 0) == VK_SUCCESS)) VW.s[i].last_tick = 0;
    for (u32 i = 0; i < VW_SLOTS; i++)
        if (VW.s[i].state == 2 && (best < 0 || VW.s[i].no > VW.s[best].no) &&
            ((int)i == VW.cur || pvkWaitForFences(s_vk.device, 1, &VW.s[i].fence, VK_TRUE, 0) == VK_SUCCESS)) best = (int)i;
    *fresh = best >= 0 && best != VW.cur;
    if (best >= 0) {
        for (u32 i = 0; i < VW_SLOTS; i++)
            if (VW.s[i].state == 2 && VW.s[i].no < VW.s[best].no) VW.s[i].state = 0;
        VW.cur = best;
    }
    pthread_mutex_unlock(&VW.mu);
    return best;
}
/* PS3RECOMP_WARP_DUMP=@<file>:<count>:<dir>: that many pictures in a row once <file> exists, <dir>/wNNNNN.ppm and
 * times.txt. They wait in memory until all are there: writing would hold the clock up. */
static struct { u8* px; double t; u64 frame, at; } s_vw_kept[256];
static void vw_dump_take(double t, u64 frame, u64 at)
{
    if (!VW.dump_wait) return;
    VW.dump_wait = 0;
    vk_wait_fences(1, &s_vk.win_fence[s_vk.win_slot], 2, __LINE__);
    vk_invalidate(&VW.dump);
    const u32 w = s_vk.sc_extent.width, h = s_vk.sc_extent.height, n = w * h;
    if (VW.dump_i < 256u && (s_vw_kept[VW.dump_i].px = malloc((size_t)n * 4u))) {
        memcpy(s_vw_kept[VW.dump_i].px, VW.dump.ptr, (size_t)n * 4u);
        s_vw_kept[VW.dump_i].t = t; s_vw_kept[VW.dump_i].frame = frame; s_vw_kept[VW.dump_i++].at = at;
    }
    if (--VW.dump_n) return;
    char name[480]; snprintf(name, sizeof name, "%s/times.txt", VW.dump_dir);
    FILE* l = fopen(name, "wb");
    u8* o = malloc((size_t)n * 3u);
    for (u32 k = 0; k < VW.dump_i; k++) {
        const u8* q = s_vw_kept[k].px;
        snprintf(name, sizeof name, "%s/w%05u.ppm", VW.dump_dir, k);
        FILE* f = o ? fopen(name, "wb") : NULL;
        for (u32 i = 0; f && i < n; i++) { o[i * 3u] = q[i * 4u + 2u]; o[i * 3u + 1u] = q[i * 4u + 1u]; o[i * 3u + 2u] = q[i * 4u]; }
        if (f) { fprintf(f, "P6\n%u %u\n255\n", w, h); fwrite(o, 3, n, f); fclose(f); }
        if (l) fprintf(l, "%u frame %llu + %.3f at %.3f ms\n", k, (unsigned long long)s_vw_kept[k].frame, s_vw_kept[k].t, (double)(s_vw_kept[k].at - s_vw_kept[0].at) / 1e6);
        free(s_vw_kept[k].px);
    }
    if (l) fclose(l);
    free(o);
    VK_LOG("warp: %u pictures written\n", VW.dump_i);
}
/* One picture for the moment `now`. present_mu held. */
static void vw_show(u64 now)
{
    if (!s_vk.windowed || !s_vk.swapchain) return;
    if (s_vk.sc_resize) {
        s_vk.sc_resize = 0; vk_swapchain_lost();
        if (!s_vk.windowed || !s_vk.swapchain) return;
        VW.resized = 1;
    }
    int fresh;
    const int i = vw_newest(&fresh);
    if (i < 0) return;
    vw_slot* s = &VW.s[i];
    if (fresh) {
        /* The game's frames come a little early or late: their even grid, followed slowly. */
        const s64 off = (s64)(s->t - (VW.t_grid + VW.period));
        if (!VW.period || off > 100000000 || off < -100000000) { VW.t_grid = s->t; if (!VW.period) VW.period = 16666667ull; }
        else { VW.t_grid += VW.period; VW.t_grid = (u64)((s64)VW.t_grid + off / 4); VW.period = (u64)((s64)VW.period + off / 32); }
        if (VW.period < 4000000ull) VW.period = 4000000ull;
        if (VW.period > 50000000ull) VW.period = 50000000ull;
        const s64 l = (s64)(now - VW.t_grid);
        if (l > 0 && l < 60000000) VW.lag = VW.lag ? (u64)((s64)VW.lag + (l - (s64)VW.lag) / 32) : (u64)l;
        VW.st_new++;
    } else if (!s->scene && !VW.resized) return;    /* a menu: nothing moves until the game says so */
    VW.resized = 0;
    double t = ((double)(s64)(now - VW.t_grid) - (double)VW.lag) / (double)VW.period;
    if (t > 2.0) t = 2.0;
    if (t < -0.5) t = -0.5;
    if (VW.at > -8.0f) t = VW.at;
    if (s->w.still) t = 0;

    const u32 ws = s_vk.win_slot = (s_vk.win_slot + 1) % VK_PRES_RING;
    vk_wait_fences(1, &s_vk.win_fence[ws], 2, __LINE__);
    const int ready = vw_ring_ready(ws);
    if (!ready) return;
    const int warp = s->scene && vw_matrices(&s->w, t, (float (*)[16])VW.r[ws].ub.ptr);
    u32 idx = 0;
    VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, VK_HIDDEN_WAIT_NS, s_vk.win_acq[ws], VK_NULL_HANDLE, &idx);
    if (r == VK_TIMEOUT || r == VK_NOT_READY) { VW.resized = VW.unseen = 1; return; }     /* nobody shows the window: the game goes on without it */
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); VW.resized = 1; return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); return; }

    int32_t dx0 = 0, dy0 = 0, dw = (int32_t)s_vk.sc_extent.width, dh = (int32_t)s_vk.sc_extent.height;
    { const u64 sw = s_vk.width, sh = s_vk.height, ew = (u64)dw, eh = (u64)dh;
      if (sw && sh && ew * sh > eh * sw) { dw = (int32_t)(eh * sw / sh); dx0 = (int32_t)(ew - (u64)dw) / 2; }
      else if (sw && sh && ew * sh < eh * sw) { dh = (int32_t)(ew * sh / sw); dy0 = (int32_t)(eh - (u64)dh) / 2; } }
    const float* vp = s->w.viewport;
    struct { int32_t rect[4]; float area[4], ndc[4]; int32_t size[2], warp, bgra; float part[4]; int32_t cells[2], k, pass; } pc = {
        .rect = { dx0, dy0, dw, dh }, .size = { (int32_t)s_vk.sc_extent.width, (int32_t)s_vk.sc_extent.height }, .warp = warp,
        .bgra = s_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM };
    if (warp) {
        const float ax = s->w.src[2] / s->w.dst[2], ay = s->w.src[3] / s->w.dst[3];
        pc.area[0] = ax; pc.area[1] = ay; pc.area[2] = s->w.src[0] - s->w.dst[0] * ax; pc.area[3] = s->w.src[1] - s->w.dst[1] * ay;
        for (u32 k = 0; k < 2u; k++) { pc.part[k] = s->w.src[k]; pc.part[2u + k] = s->w.src[k] + s->w.src[2u + k]; }
        pc.ndc[0] = 2.0f / vp[2]; pc.ndc[1] = -2.0f / vp[3]; pc.ndc[2] = -1.0f - vp[0] * pc.ndc[0]; pc.ndc[3] = 1.0f - vp[1] * pc.ndc[1];
    }
    pc.k = 1; pc.pass = 1;
    if (warp) {
        do { pc.k++; pc.cells[0] = (int32_t)((s->dw + (u32)pc.k - 1u) / (u32)pc.k); pc.cells[1] = (int32_t)((s->dh + (u32)pc.k - 1u) / (u32)pc.k); }
        while (pc.cells[0] * pc.cells[1] >= 1 << 19);
        const VkDeviceSize need = (VkDeviceSize)pc.cells[0] * (u32)pc.cells[1] * 4u;
        if (VW.r[ws].n_cells < need) {
            vk_destroy_buffer(&VW.r[ws].cells); memset(&VW.r[ws].cells, 0, sizeof VW.r[ws].cells); VW.r[ws].n_cells = 0;
            if (vk_create_device_buffer(&VW.r[ws].cells, need, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return;
            VW.r[ws].n_cells = need;
        }
    }
    const vk_eng_obj* L[2] = { s->layer[0] ? &s_eobj[s->layer[0]] : NULL, s->layer[1] ? &s_eobj[s->layer[1]] : NULL };
    const VkImageView cv = s->color.view, dv = warp ? s->ds.dview : cv;
    VkDescriptorImageInfo ii[6] = {
        { VW.smp, cv, VK_IMAGE_LAYOUT_GENERAL }, { VW.smp, dv, VK_IMAGE_LAYOUT_GENERAL },
        { VW.smp, warp ? s->id_view : VW.none_id, VK_IMAGE_LAYOUT_GENERAL },
        { VW.smp, warp ? L[0]->im.view : cv, VK_IMAGE_LAYOUT_GENERAL }, { VW.smp, warp ? L[1]->im.view : cv, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, VW.r[ws].out.view, VK_IMAGE_LAYOUT_GENERAL } };
    VkWriteDescriptorSet wr[7];
    const VkDescriptorBufferInfo cbi = { VW.r[ws].cells.buf ? VW.r[ws].cells.buf : VW.r[ws].ub.buf, 0, VK_WHOLE_SIZE };
    wr[6] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = VW.r[ws].set, .dstBinding = 7, .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &cbi };
    for (u32 k = 0; k < 6u; k++)
        wr[k] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = VW.r[ws].set, .dstBinding = k, .descriptorCount = 1,
                                        .descriptorType = k == 5u ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[k] };
    pvkUpdateDescriptorSets(s_vk.device, 7, wr, 0, NULL);

    VkCommandBuffer cb = s_vk.win_cmd[ws];
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS || pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return;
    vk_barrier_image_on(cb, VW.r[ws].out.img, VK_IMAGE_ASPECT_COLOR_BIT, ready < 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, VW.pipe);
    pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, VW.pl, 0, 1, &VW.r[ws].set, 0, NULL);
    if (warp) {
        pvkCmdFillBuffer(cb, VW.r[ws].cells.buf, 0, VK_WHOLE_SIZE, 0);
        vk_cmd_after_everything(cb);
        pc.pass = 0;
        pvkCmdPushConstants(cb, VW.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        pvkCmdDispatch(cb, ((u32)pc.cells[0] + 7u) / 8u, ((u32)pc.cells[1] + 7u) / 8u, 1);
        vk_cmd_after_everything(cb);
        pc.pass = 1;
    }
    pvkCmdPushConstants(cb, VW.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    pvkCmdDispatch(cb, (s_vk.sc_extent.width + 7u) / 8u, (s_vk.sc_extent.height + 7u) / 8u, 1);
    vk_cmd_after_everything(cb);
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    const VkImageCopy whole = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                .extent = { s_vk.sc_extent.width, s_vk.sc_extent.height, 1 } };
    pvkCmdCopyImage(cb, VW.r[ws].out.img, VK_IMAGE_LAYOUT_GENERAL, s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
    if (VW.dump_n && VW.dump_gate[0]) { FILE* g = fopen(VW.dump_gate, "rb"); if (g) { fclose(g); VW.dump_gate[0] = 0; } }
    if (VW.dump_n && !VW.dump_gate[0] && warp) {
        if (!VW.dump.buf) vk_create_host_buffer(&VW.dump, (VkDeviceSize)s_vk.sc_extent.width * s_vk.sc_extent.height * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const VkBufferImageCopy rg = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { s_vk.sc_extent.width, s_vk.sc_extent.height, 1 } };
        if (VW.dump.buf) { pvkCmdCopyImageToBuffer(cb, VW.r[ws].out.img, VK_IMAGE_LAYOUT_GENERAL, VW.dump.buf, 1, &rg); VW.dump_wait = 1; }
    }
    VkBufferImageCopy panel[2 * BENCH_R + 1];
    VkBuffer hud_buf = s_vk.hud_atlas.buf;
    const int panel_on = s_vk.hud_format_ok && s_vk.hud_enabled == 2;
    const u32 hud = panel_on ? vk_bench_regions(dx0 + 12, dy0 + 12, dx0 + dw, dy0 + dh, panel, &hud_buf)
                             : vk_fps_hud_regions(dx0 + 12, dy0 + 12, dx0 + dw, dy0 + dh);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    if (hud) {
        b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        pvkCmdCopyBufferToImage(cb, hud_buf, s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, hud, panel_on ? panel : s_vk.hud_regions);
    }
    vk_osk_draw(cb, s_vk.sc_images[idx], dx0, dy0, dx0 + dw, dy0 + dh);
    b.dstAccessMask = 0; b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) return;
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.win_acq[ws], .pWaitDstStageMask = &stage,
                        .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &s_vk.sc_done[idx] };
    VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
                            .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx };
    pvkResetFences(s_vk.device, 1, &s_vk.win_fence[ws]);
    /* A queue of its own needs no lock against the game's; the shared one does. */
    const int shared = VW.queue == s_vk.queue;
    if (shared) pthread_mutex_lock(&s_vk.queue_mu);
    s->ring = ws; VW.ring_tick[ws] = VW.tick;
    __atomic_store_n(&s->last_tick, VW.tick, __ATOMIC_RELEASE);
    r = pvkQueueSubmit(VW.queue, 1, &si, s_vk.win_fence[ws]);
    if (r == VK_SUCCESS) r = pvkQueuePresentKHR(VW.queue, &pi);
    if (shared) pthread_mutex_unlock(&s_vk.queue_mu);
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) vk_fps_hud_presented();
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) { vk_swapchain_lost(); VW.resized = 1; }
    else if (r != VK_SUCCESS) VK_LOG("the window's picture failed (VkResult %d)\n", (int)r);
    vw_dump_take(t, s->no, now);
    if (!s->scene) VW.st_plain++;
    VW.st_show++; VW.st_s += t;
    const u64 done = vw_ns();
    if (VW.st_prev && done - VW.st_prev > VW.st_gap) VW.st_gap = done - VW.st_prev;
    VW.st_prev = done;
}
static void* vw_main(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "screen-clock");
    u64 next = vw_ns();
    while (!__atomic_load_n(&VW.stop, __ATOMIC_ACQUIRE)) {
        /* Where the driver only has the queue that waits for the screen (FIFO), more pictures than the screen shows would stand in it, and the
         * driver would stop the game's own work with them. A little fewer never wait. */
        u64 step = VW.step;
        if (s_vk.present_mode == VK_PRESENT_MODE_FIFO_KHR) {
            const int hz = s_vk.screen_hz > 23 ? s_vk.screen_hz : 60;
            const u64 least = (u64)(1e9 / (hz - 0.5));
            if (step < least) step = least;
        }
        next += step;
        u64 now = vw_ns();
        if (now > next + step) { VW.st_late += (now - next) / step; next = now; }
        else if (now < next) { const struct timespec ts = { (time_t)(next / 1000000000ull), (long)(next % 1000000000ull) }; clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL); }
        pthread_mutex_lock(&s_vk.present_mu);
        VW.tick++;
        vw_show(next);
        const int unseen = VW.unseen; VW.unseen = 0;
        pthread_mutex_unlock(&s_vk.present_mu);
        if (unseen) usleep(5000);       /* or this thread would take the lock again before the game's gets it */
        if (VW.stats && (now = vw_ns()) - VW.st_t > 5000000000ull) {
            if (VW.st_t && VW.st_show) {
                const double sec = (now - VW.st_t) / 1e9;
                fprintf(stderr, "[warp] %.1f pictures/s from %.1f frames/s, longest gap %.1f ms, %llu ticks missed, %llu frames without a slot, %llu plain, on average %.2f frames on, lag %.1f ms, period %.2f ms\n",
                        VW.st_show / sec, VW.st_new / sec, VW.st_gap / 1e6, (unsigned long long)VW.st_late, (unsigned long long)VW.st_drop,
                        (unsigned long long)VW.st_plain, VW.st_s / (double)VW.st_show, VW.lag / 1e6, VW.period / 1e6);
            }
            VW.st_t = now; VW.st_show = VW.st_new = VW.st_gap = VW.st_late = VW.st_drop = VW.st_plain = 0; VW.st_s = 0;
        }
    }
    return NULL;
}
static int vk_eng_warp_start(void* user, double hz)
{
    (void)user;
    if (VW.on || !vw_want() || !s_vk.windowed || !(s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT) || hz < 30) return VW.on;
    const char* e;
    if ((e = getenv("PS3RECOMP_WARP_STATS"))) VW.stats = atoi(e);
    if ((e = getenv("PS3RECOMP_WARP_AT")) && *e) VW.at = strtof(e, NULL);
    if ((e = getenv("PS3RECOMP_WARP_DUMP")) && sscanf(e, "@%399[^:]:%d:%399s", VW.dump_gate, &VW.dump_n, VW.dump_dir) != 3) VW.dump_n = 0;
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    VkDescriptorSetLayoutBinding lb[8];
    for (u32 k = 0; k < 8u; k++)
        lb[k] = (VkDescriptorSetLayoutBinding){ k, k >= 6u ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : k == 5u ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                 : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 8, .pBindings = lb };
    VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 96 };
    VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &VW.dsl,
                                       .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof rsx_vk_warp_comp_spv, .pCode = rsx_vk_warp_comp_spv };
    VkShaderModule sm = VK_NULL_HANDLE;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &VW.smp) != VK_SUCCESS || pvkCreateDescriptorSetLayout(s_vk.device, &dci, NULL, &VW.dsl) != VK_SUCCESS ||
        pvkCreatePipelineLayout(s_vk.device, &lci, NULL, &VW.pl) != VK_SUCCESS || pvkCreateShaderModule(s_vk.device, &smi, NULL, &sm) != VK_SUCCESS) goto no;
    VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" }, .layout = VW.pl };
    const VkResult pr_ = pvkCreateComputePipelines(s_vk.device, s_vk.pso_cache, 1, &cpi, NULL, &VW.pipe);
    pvkDestroyShaderModule(s_vk.device, sm, NULL);
    if (pr_ != VK_SUCCESS) goto no;
    VkDescriptorPoolSize ps[3] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 5 * VK_PRES_RING }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_PRES_RING },
                                   { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * VK_PRES_RING } };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = VK_PRES_RING, .poolSizeCount = 3, .pPoolSizes = ps };
    if (pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &VW.pool) != VK_SUCCESS) goto no;
    for (u32 k = 0; k < VK_PRES_RING; k++) {
        VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = VW.pool, .descriptorSetCount = 1, .pSetLayouts = &VW.dsl };
        if (pvkAllocateDescriptorSets(s_vk.device, &ai, &VW.r[k].set) != VK_SUCCESS || vk_create_host_buffer(&VW.r[k].ub, VW_IDS * 64u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) goto no;
        VkDescriptorBufferInfo bi = { VW.r[k].ub.buf, 0, VK_WHOLE_SIZE };
        VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = VW.r[k].set, .dstBinding = 6, .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi };
        pvkUpdateDescriptorSets(s_vk.device, 1, &w, 0, NULL);
    }
    for (u32 i = 0; i < VW_SLOTS; i++) {
        VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if (pvkCreateFence(s_vk.device, &fci, NULL, &VW.s[i].fence) != VK_SUCCESS) goto no;
    }
    /* What stands at the object numbers' place in a menu. */
    if (vk_begin()) goto no;
    if (!vw_depth_size(&VW.none, 8, 8)) { vk_submit_and_wait(); goto no; }
    vk_submit_and_wait();
    VW.none_id = VW.none.id_view;
    VW.queue = s_vk.queue2 ? s_vk.queue2 : s_vk.queue;
    VW.step = (u64)(1e9 / hz);
    if (pthread_create(&VW.thread, NULL, vw_main, NULL)) goto no;
    VW.on = 1;
    VK_LOG("frames in between: %.2f a second from the finished picture, %s queue\n", hz, s_vk.queue2 ? "own" : "shared");
    return 1;
no:
    VK_LOG("frames in between: not possible here\n");
    return 0;
}
static void vw_shutdown(void)                       /* the device is idle and goes next: its objects with it */
{
    if (!VW.on) return;
    __atomic_store_n(&VW.stop, 1, __ATOMIC_RELEASE);
    pthread_join(VW.thread, NULL);
    VW.on = 0;
}
