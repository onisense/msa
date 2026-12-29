/* Sharper menu pictures. PS3RECOMP_HD_TEXTURES=<file> names a pack made from the game's own pictures by tools/hd_ui.py: each entry
 * is known by the hash of the bytes the game puts in memory for it (eng_texture_content_hash) and its size there. When the game
 * makes a texture of such bytes, the larger picture goes to the video card instead; the game notices nothing, its coordinates
 * run 0..1 as before. Looked up only when a texture is made or its bytes change, so it costs a race nothing.
 * File: "MSHDUI1\0", u32 count, u32 0, then entries sorted by hash, then the pictures (BC3, every level, largest first). */
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef PS3_MINGW
#define HD_O_BINARY _O_BINARY
#else
#define HD_O_BINARY 0
#endif
typedef struct { u64 hash; u16 w, h, W, H; u32 levels, bytes; u64 at; } hd_entry;
static struct { const u8* map; size_t size; const hd_entry* e; u32 n; u32 used; } s_hd;

static void hd_open(void)
{
    const char* path = getenv("PS3RECOMP_HD_TEXTURES");
    if (!path || !*path) return;
    const int fd = open(path, O_RDONLY | O_CLOEXEC | HD_O_BINARY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size < 16) { fprintf(stderr, "[hd] cannot read %s\n", path); if (fd >= 0) close(fd); return; }
    void* p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return;
    u32 n; memcpy(&n, (const u8*)p + 8, 4);
    if (memcmp(p, "MSHDUI1", 8) || 16 + (u64)n * sizeof(hd_entry) > (u64)st.st_size) { fprintf(stderr, "[hd] %s is no picture pack\n", path); munmap(p, (size_t)st.st_size); return; }
    s_hd.map = (const u8*)p; s_hd.size = (size_t)st.st_size; s_hd.e = (const hd_entry*)(s_hd.map + 16); s_hd.n = n;
    fprintf(stderr, "[hd] %u sharper pictures\n", n);
}
static const hd_entry* hd_find(u64 hash, u32 w, u32 h)
{
    u32 a = 0, b = s_hd.n;
    while (a < b) { const u32 m = (a + b) / 2; if (s_hd.e[m].hash < hash) a = m + 1; else b = m; }
    for (; a < s_hd.n && s_hd.e[a].hash == hash; a++) {
        const hd_entry* e = &s_hd.e[a];
        if (e->w == w && e->h == h && e->levels && e->levels <= RSX_MAX_TEXTURE_LEVELS && e->at + e->bytes <= s_hd.size) return e;
    }
    return NULL;
}
/* The larger picture as a texture of its own, or 0. */
static u32 hd_upload(const hd_entry* e, u32 remap, u32 fmt)
{
    const u32 handle = g.be->texture_create(g.be->user, RSX_BE_FMT_BC3, e->W, e->H, e->levels, 1, remap, fmt);
    if (!handle) return 0;
    const u8* src = s_hd.map + e->at;
    u32 left = e->bytes;
    for (u32 m = 0; m < e->levels; m++) {
        const u32 w = e->W >> m ? e->W >> m : 1u, h = e->H >> m ? e->H >> m : 1u, row = (w + 3u) / 4u * 16u, rows = (h + 3u) / 4u;
        if (row * rows > left) { g.be->texture_release(g.be->user, handle); return 0; }
        g.be->texture_upload(g.be->user, handle, 0, m, w, h, src, row, rows);
        src += row * rows; left -= row * rows;
    }
    s_hd.used++;
    return handle;
}
