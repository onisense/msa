/*
 * MotorStorm port: HLE behaviour fixes that ps3recomp gets wrong for this title.
 * Registered after ppu_hle_init(), so they override the generated NID table.
 *
 * cellGameBootCheck (NID 0xF52639EA): ps3recomp always reports attributes = 0. RPCS3 (and
 * firmware) set CELL_GAME_ATTRIBUTE_PATCH (bit 0) for a disc game whose update is installed
 * in /dev_hdd0/game/<id>. MotorStorm mounts ms3patchv0106..0101.psarc only when
 * type == DISC && (attributes & PATCH) (func_002B185C); without the bit it never sees
 * shaderpatch.rpk and later calls through NULL vtables.
 */
#include "ppu_recomp.h"
#include <cstdio>
#include <unistd.h>
#include <cstdlib>
#include <sys/stat.h>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <thread>
#include <chrono>
#include <cmath>
#include "menu_clock.h"
#include <functional>
#include "ps3emu/nid.h"
#include <algorithm>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>

extern "C" {
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
const char* cellGame_get_title_id(void);
int32_t cellGameBootCheck(uint32_t* type, uint32_t* attributes, void* size, char* dirName);
}

extern "C" uint8_t* vm_base;
extern "C" const char* np_psnr_identity(void);   /* np_psnr.c */
#include <cstring>
static const uint32_t CELL_GAME_ATTRIBUTE_PATCH = 1u << 0;

static bool update_installed()
{
    const char* hdd0 = getenv("PS3_HDD0_ROOT");
    if (!hdd0 || !*hdd0) return false;
    char p[1024];
    snprintf(p, sizeof p, "%s/game/%s/PARAM.SFO", hdd0, cellGame_get_title_id());
    struct stat st;
    return stat(p, &st) == 0;
}

static void hle_cellGameBootCheck(ppu_context* ctx)
{
    /* cellGame.c takes the GUEST addresses in pointer-typed parameters. */
    uint32_t type_ea = (uint32_t)ctx->gpr[3], attr_ea = (uint32_t)ctx->gpr[4];
    int32_t rc = cellGameBootCheck((uint32_t*)(uintptr_t)type_ea, (uint32_t*)(uintptr_t)attr_ea,
                                   (void*)(uintptr_t)(uint32_t)ctx->gpr[5],
                                   (char*)(uintptr_t)(uint32_t)ctx->gpr[6]);
    if (rc == 0 && attr_ea && type_ea && vm_read32(type_ea) == 1 /* DISC */ && update_installed()) {
        vm_write32(attr_ea, vm_read32(attr_ea) | CELL_GAME_ATTRIBUTE_PATCH);
        fprintf(stderr, "[port] cellGameBootCheck: disc + installed update -> attributes |= PATCH\n");
    }
    ctx->gpr[3] = (uint64_t)(int64_t)rc;
}

/* cellSslCertificateLoader (NID 0x571AFACA): ps3recomp always reports required = 0, and the
 * title's HTTP client then dies with "CellHttpClient.cpp (128): Could not fetch proper cert
 * size", calls through NULL and exitspawns. Same behaviour as RPCS3's HLE: concatenate
 * /dev_flash/data/cert/CA%02d.cer for every set flag bit (bit i-1 -> cert i), with the
 * renumbering RPCS3 applies to the 'normal' set when the Baltimore bit is set.
 * r3 = u64 flag, r4 = buffer EA, r5 = size, r6 = required EA (non-zero: size query only). */
static std::string read_cert(int id, bool normal)
{
    enum { Baltimore = 6, Class3G2V2 = 13, ClassSSV4 = 15, EntrustNet = 18, GTECyberTrustGlobal = 23 };
    int n = id;
    if (normal && id >= Baltimore && id <= GTECyberTrustGlobal) {
        if (id == Baltimore) n = GTECyberTrustGlobal;
        else if (id == Class3G2V2) n = Baltimore;
        else if (id == EntrustNet) n = ClassSSV4;
        else n = id - 1;
    }
    const char* fw = getenv("PS3_DEV_FLASH");
    char p[1024];
    snprintf(p, sizeof p, "%s/data/cert/CA%02d.cer", fw && *fw ? fw : ".", n);
    FILE* f = fopen(p, "rb");
    if (!f) { fprintf(stderr, "[port] cellSsl: missing certificate %s\n", p); return std::string(); }
    std::string s;
    char buf[4096];
    size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, r);
    fclose(f);
    return s;
}

static void hle_cellSslCertificateLoader(ppu_context* ctx)
{
    const uint64_t flag = ctx->gpr[3];
    const uint32_t buf = (uint32_t)ctx->gpr[4], size = (uint32_t)ctx->gpr[5], req = (uint32_t)ctx->gpr[6];
    const bool normal = (flag >> (6 - 1)) & 1;   /* Baltimore bit */
    std::string all;
    for (int i = 1; i <= 58; i++)
        if ((flag >> (i - 1)) & 1) all += read_cert(i, normal);
    if (req) {
        vm_write32(req, (uint32_t)all.size());
    } else if (buf && size) {
        uint32_t n = (uint32_t)all.size() < size ? (uint32_t)all.size() : size - 1;
        for (uint32_t i = 0; i + 1 < size; i++) vm_write8(buf + i, 0);
        for (uint32_t i = 0; i < n; i++) vm_write8(buf + i, (uint8_t)all[i]);
    }
    static int logged = 0;
    if (logged++ < 4)
        fprintf(stderr, "[port] cellSslCertificateLoader(flag=0x%llX, %s) -> %u bytes\n",
                (unsigned long long)flag, req ? "size query" : "fill", (unsigned)all.size());
    ctx->gpr[3] = 0;
}

/* PS3_GAME_LOG=1: print what the title passes to its stubbed debug printers (see
 * tools/patch_gamelog.py). Integer and string arguments only; a repeated format is limited to
 * its first 12 occurrences so a per-frame message cannot flood the log. */
static int game_log_readable(uint32_t ea)
{
    return (ea >= 0x00010000u && ea < 0x013C0000u) || (ea >= 0x0E000000u && ea < 0x1BA00000u) ||
           (ea >= 0xD0000000u && ea < 0xD0400000u);
}

extern "C" void port_game_log(ppu_context* ctx, int kind)
{
    static int s_on = -1;
    if (s_on < 0) s_on = getenv("PS3_GAME_LOG") ? 1 : 0;
    if (!s_on) return;
    const uint32_t fmt = (uint32_t)ctx->gpr[3];
    if (!game_log_readable(fmt)) return;
    enum { SLOTS = 4096 };
    static std::atomic<uint32_t> s_seen[SLOTS];
    static std::atomic<uint32_t> s_count[SLOTS];
    uint32_t h = (fmt * 2654435761u) >> 20;
    int slot = -1;
    for (int probe = 0; probe < 32; probe++, h = (h + 1) & (SLOTS - 1)) {
        uint32_t cur = 0;
        if (s_seen[h].compare_exchange_strong(cur, fmt) || cur == fmt) { slot = (int)h; break; }
    }
    if (slot < 0 || s_count[slot].fetch_add(1) >= 12) return;

    char out[512]; size_t n = 0; int gpr = 4;
    const auto put = [&](char c) { if (n + 1 < sizeof out) out[n++] = c; };
    for (uint32_t p = fmt, end = fmt + 300; p < end; p++) {
        char c = (char)vm_read8(p);
        if (!c) break;
        if (c != '%') { if (c != '\n') put(c); continue; }
        char spec[16]; size_t sn = 0; spec[sn++] = '%';
        char conv = 0;
        while (++p < end && sn + 2 < sizeof spec) {
            conv = (char)vm_read8(p);
            if (!conv) break;
            if (strchr("diuxXpcsfgeEG%", conv)) break;
            if (conv != 'l' && conv != 'h' && conv != 'z') spec[sn++] = conv;
        }
        if (!conv) break;
        char tmp[240]; tmp[0] = 0;
        if (conv == '%') { put('%'); continue; }
        if (conv == 'f' || conv == 'g' || conv == 'e' || conv == 'E' || conv == 'G') { snprintf(tmp, sizeof tmp, "<float>"); }
        else if (gpr > 10) { snprintf(tmp, sizeof tmp, "<stack>"); }
        else if (conv == 's') {
            const uint32_t a = (uint32_t)ctx->gpr[gpr++];
            if (game_log_readable(a)) {
                size_t i = 0;
                for (; i + 1 < sizeof tmp && i < 200; i++) { tmp[i] = (char)vm_read8(a + (uint32_t)i); if (!tmp[i]) break; }
                tmp[i] = 0;
            } else snprintf(tmp, sizeof tmp, "<ptr 0x%08X>", a);
        } else {
            const uint32_t v = (uint32_t)ctx->gpr[gpr++];
            spec[sn++] = conv == 'p' ? 'x' : conv; spec[sn] = 0;
            snprintf(tmp, sizeof tmp, spec, v);
        }
        for (const char* t = tmp; *t; t++) put(*t);
    }
    out[n] = 0;
    fprintf(stderr, "[game%d t%u lr=%08X] %s\n", kind, (unsigned)ctx->thread_id, (uint32_t)ctx->lr, out);
}

/* PS3_FUNC_TRACE=1: entry of the functions tools/patch_gamelog.py instruments. First 8 calls of each,
 * then every 4096th. */
extern "C" void port_func_trace(ppu_context* ctx, uint32_t addr)
{
    static int s_on = -1;
    if (s_on < 0) s_on = getenv("PS3_FUNC_TRACE") ? 1 : 0;
    if (!s_on) return;
    enum { SLOTS = 64 };
    static std::atomic<uint32_t> s_addr[SLOTS];
    static std::atomic<uint32_t> s_n[SLOTS];
    uint32_t c = 0;
    for (uint32_t h = (addr >> 2) % SLOTS, probe = 0; probe < SLOTS; probe++, h = (h + 1) % SLOTS) {
        uint32_t cur = 0;
        if (s_addr[h].compare_exchange_strong(cur, addr) || cur == addr) { c = s_n[h].fetch_add(1); break; }
    }
    if (c < 8 || (c & 0xFFF) == 0)
        fprintf(stderr, "[ftrace] func_%08X #%u r3=%08X r4=%08X r5=%08X lr=%08X t%u\n", addr, c,
                (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id);
}

/* PS3_MUSIC_TRACE=1: every method of the audio manager (vtable 0xFD16B4, port/music_trace.inc).
 * Slot 57 starts the front-end music and, through func_000AED50, SwapMusicWorkspaceThread; slot 7
 * calls slot 57 when its argument is non-zero. First calls of each method, then every 4096th. */
#define MT(addr, slot) \
    static void mt_##addr(ppu_context* ctx) { \
        static std::atomic<uint32_t> n{0}; const uint32_t c = n.fetch_add(1); \
        if (c < 6 || (c & 0xFFF) == 0) \
            fprintf(stderr, "[music] slot%d %s #%u this=%08X r4=%08X r5=%08X lr=%08X t%u\n", slot, #addr, c, \
                    (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); \
        func_##addr(ctx); \
    }
#include "music_trace.inc"
#undef MT

/* cellNetCtlGetState (NID 0x8B3EBA69). ps3recomp fails the query when offline, to suit LBP. This
 * title's [CheckNetwork] state machine (func_00370CA4) treats an error as "ask again next frame",
 * so it polled forever. Answer as a console with no link: success, Disconnected (0). With PS3_NET_ONLINE
 * (the launcher's "network in the game") the link is up: IPObtained (3). */
static void hle_cellNetCtlGetState(ppu_context* ctx)
{
    const uint32_t state = (uint32_t)ctx->gpr[3];
    static int s_n = 0;
    static const uint32_t s_link = getenv("PS3_NET_ONLINE") ? 3 : 0;
    /* r31 at this call site is the [CheckNetwork] object; +0xC is its state, and the byte at
     * [0x12E74AC]+0x30 is the flag that state 2 waits for. Logged sparsely to see them over time. */
    if (s_n < 8 || (s_n & 0xFF) == 0) {
        const uint32_t obj = (uint32_t)ctx->gpr[31], g = vm_read32(0x012E74ACu);
        fprintf(stderr, "[port] cellNetCtlGetState #%d -> CELL_OK, %s (lr=0x%08X) state=%u flag30=%u\n",
                s_n, s_link ? "IPObtained" : "Disconnected", (uint32_t)ctx->lr, obj ? vm_read32(obj + 0xC) : 0u, g ? (uint32_t)vm_read8(g + 0x30) : 0u);
    }
    s_n++;
    if (state) vm_write32(state, s_link);
    ctx->gpr[3] = 0;
}

/* cellHttpInitCookie (NID 0x9638F766): missing in ps3recomp. Offline port, no cookie jar. */
static void hle_cellHttpInitCookie(ppu_context* ctx)
{
    fprintf(stderr, "[port] cellHttpInitCookie(pool=0x%08X, size=0x%X) -> CELL_OK (no cookies)\n",
            (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4]);
    ctx->gpr[3] = 0;
}

/* cellGameGetHomeDataExportPath (NID 0x59B1EDE1): missing in ps3recomp, so the title read an
 * unwritten buffer and tried to create "<garbage>rewards.xml". RPCS3 (baseline 7:04.29) answers
 * CELL_GAME_ERROR_NOAPP (PlayStation Home is gone) and writes nothing. */
static void hle_cellGameGetHomeDataExportPath(ppu_context* ctx)
{
    ctx->gpr[3] = ctx->gpr[3] ? 0x8002CB08u : 0x8002CB07u;   /* NOAPP / PARAM */
}

/* cellAdecOpenEx (NID 0x8B5551A4): missing in ps3recomp. The movie player (evologo_60.avi: MPEG-4
 * ASP video + AC-3 audio) opens its audio decoder with it; unresolved, the handle stayed unwritten
 * and the audio stream never produced PCM. Same arguments as cellAdecOpen except the resource
 * struct (CellAdecResourceEx), which the HLE decoder ignores. */
extern "C" int cellAdecOpen(const void* type, const void* res, const void* cb, void* handle);
static void hle_cellAdecOpenEx(ppu_context* ctx)
{
    ctx->gpr[3] = (uint32_t)cellAdecOpen((const void*)(uintptr_t)(uint32_t)ctx->gpr[3],
                                         (const void*)(uintptr_t)(uint32_t)ctx->gpr[4],
                                         (const void*)(uintptr_t)(uint32_t)ctx->gpr[5],
                                         (void*)(uintptr_t)(uint32_t)ctx->gpr[6]);
}

/* cellUserInfoGetStat(id, stat): ps3recomp accepted only id 1, but the title asks for
 * CELL_SYSUTIL_USERID_CURRENT (0) -- as RPCS3's baseline shows ("cellUserInfoGetStat(id=0")
 * -- got NOUSER, hashed an empty user and looked for its liveries in Liveries/00000000/
 * (RPCS3: Liveries/44c43595/). Answer for the current user like RPCS3 does.
 * CellUserInfoUserStat = { u32 id; char name[64]; }. */
static void hle_cellUserInfoGetStat(ppu_context* ctx)
{
    const uint32_t id = (uint32_t)ctx->gpr[3], stat = (uint32_t)ctx->gpr[4];
    if (!stat) { ctx->gpr[3] = 0x8002B203u; return; }   /* CELL_USERINFO_ERROR_PARAM */
    if (id != 0 && id != 1) { ctx->gpr[3] = 0x8002B204u; return; }   /* CELL_USERINFO_ERROR_NOUSER */
    vm_write32(stat, 1);
    char* name = (char*)(vm_base + stat + 4);
    memset(name, 0, 64);
    const char* nick = np_psnr_identity();   /* PS3_NP_ONLINE_ID; the title shows this name offline */
    strncpy(name, nick ? nick : "User", 63);
    fprintf(stderr, "[port] cellUserInfoGetStat(id=%u) -> user 1 '%s'\n", id, name);
    ctx->gpr[3] = 0;
}

/* sys_mempool_* (sysPrxForUser): missing in ps3recomp; RPCS3 implements them in HLE
 * (Emu/Cell/Modules/sys_mempool.cpp). Same semantics: a pool is a vector of free block EAs
 * carved from the guest chunk, LIFO allocation, ids from 1. Host mutex/condvar instead of
 * guest sys_mutex/sys_cond (nothing in the title inspects those ids). */
struct MemPool { uint32_t chunk; uint64_t chunk_size, block_size; std::vector<uint32_t> free_blocks; };
static std::mutex s_mp_lock;
static std::condition_variable s_mp_cv;
static std::map<uint32_t, MemPool> s_mp;
static uint32_t s_mp_next = 1;

static void hle_sys_mempool_create(ppu_context* ctx)
{
    const uint32_t out = (uint32_t)ctx->gpr[3], chunk = (uint32_t)ctx->gpr[4];
    const uint64_t chunk_size = ctx->gpr[5], block_size = ctx->gpr[6];
    uint64_t align = ctx->gpr[7];
    if (align == 0 || align == 2) align = 4;
    if (!block_size || block_size > chunk_size || (align & (align - 1)) || (chunk & 7)) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010002u;   /* CELL_EINVAL */
        return;
    }
    std::lock_guard<std::mutex> g(s_mp_lock);
    uint32_t id = s_mp_next++;
    MemPool& p = s_mp[id];
    p.chunk = chunk; p.chunk_size = chunk_size; p.block_size = block_size;
    for (uint64_t i = 0; i < chunk_size / block_size; i++)
        p.free_blocks.push_back(chunk + (uint32_t)(i * block_size));
    if (out) vm_write32(out, id);
    fprintf(stderr, "[port] sys_mempool_create -> id=%u chunk=0x%08X size=0x%llX block=0x%llX (%zu blocks)\n",
            id, chunk, (unsigned long long)chunk_size, (unsigned long long)block_size, p.free_blocks.size());
    ctx->gpr[3] = 0;
}

static void hle_sys_mempool_destroy(ppu_context* ctx)
{
    std::lock_guard<std::mutex> g(s_mp_lock);
    s_mp.erase((uint32_t)ctx->gpr[3]);
    s_mp_cv.notify_all();
}

static void hle_sys_mempool_free_block(ppu_context* ctx)
{
    const uint32_t id = (uint32_t)ctx->gpr[3], blk = (uint32_t)ctx->gpr[4];
    std::lock_guard<std::mutex> g(s_mp_lock);
    auto it = s_mp.find(id);
    if (it == s_mp.end() || blk > it->second.chunk + it->second.chunk_size) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010002u;
        return;
    }
    it->second.free_blocks.push_back(blk);
    s_mp_cv.notify_one();
    ctx->gpr[3] = 0;
}

static void hle_sys_mempool_try_allocate_block(ppu_context* ctx)
{
    std::lock_guard<std::mutex> g(s_mp_lock);
    auto it = s_mp.find((uint32_t)ctx->gpr[3]);
    uint32_t blk = 0;
    if (it != s_mp.end() && !it->second.free_blocks.empty()) {
        blk = it->second.free_blocks.back();
        it->second.free_blocks.pop_back();
    }
    ctx->gpr[3] = blk;
}

static void hle_sys_mempool_allocate_block(ppu_context* ctx)
{
    const uint32_t id = (uint32_t)ctx->gpr[3];
    std::unique_lock<std::mutex> g(s_mp_lock);
    for (;;) {
        auto it = s_mp.find(id);
        if (it == s_mp.end()) { ctx->gpr[3] = 0; return; }
        if (!it->second.free_blocks.empty()) {
            ctx->gpr[3] = it->second.free_blocks.back();
            it->second.free_blocks.pop_back();
            return;
        }
        s_mp_cv.wait(g);
    }
}

static void hle_sys_mempool_get_count(ppu_context* ctx)
{
    std::lock_guard<std::mutex> g(s_mp_lock);
    auto it = s_mp.find((uint32_t)ctx->gpr[3]);
    ctx->gpr[3] = it == s_mp.end() ? (uint64_t)(int64_t)(int32_t)0x80010002u : it->second.free_blocks.size();
}

/* The title's job "gate" (vtable 0x01098A08: +8 guard, +0xC gate word) can deadlock in its own code.
 * func_00E9B9DC(close) takes the guard and then spins for the gate still holding it; opening needs the
 * guard, and func_00E9B97C (wait until open) takes the two in the opposite order. A job restarted before
 * its worker has opened the gate of the previous run therefore hangs both for good: seen after the
 * Evolution logo, the main thread closing (lr 0xE9BA2C) and the worker opening (lr 0xE9BA0C).
 * Close without holding the guard across the wait; uncontended it does what the original does. Every
 * "[gate-fix]" line is a hang the original could not have left. MSA_GATE_FIX=0 restores the original. */
extern "C" int ppu_stwcx32(uint64_t ea, uint32_t expected, uint32_t val);
/* The last openings and closings of all gates; printed for a gate somebody has waited a second for. */
static struct { uint32_t gate, lr, tid; int kind; double ms; } s_gate_ev[4096]; static std::atomic<uint32_t> s_gate_evn{0};
static double gate_ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static void gate_note(ppu_context* ctx, uint32_t x, int kind, uint32_t lr) { auto& e = s_gate_ev[s_gate_evn++ & 4095]; e = { x, lr, (uint32_t)ctx->thread_id, kind, gate_ms() }; }
static void gate_say(uint32_t x)
{
    static const char* const K[] = { "closes", "closed", "opens", "opened", "leaves", "begins the records anew, held", "waits for the frame before", "has waited", "empties the left" };
    const uint32_t n = s_gate_evn; const double now = gate_ms(); uint32_t batch = 0;
    for (uint32_t b = 0x1816F880u; b < 0x18172600u; b += 0x50) if (vm_read32(b) == 0x01098970u && vm_read32(b + 0xCu) == x) batch = b;
    fprintf(stderr, "[gate] %08X shut for a second: guard %u word %u, batch %08X state %X flags %X; of the last %u events its own:\n", x, vm_read32(x + 8), vm_read32(x + 0xC),
            batch, batch ? vm_read32(batch + 0x30u) >> 16 : 0, batch ? vm_read32(batch + 0x40u) : 0, n < 4096 ? n : 4096);
    for (uint32_t i = n < 4096 ? 0 : n - 4096; i != n; i++) { const auto& e = s_gate_ev[i & 4095]; if (e.gate == x || n - i < 700) {
        uint32_t type = 0, rec = 0; for (uint32_t b = 0x1816F880u; e.kind < 4 && b < 0x18172600u; b += 0x50) if (vm_read32(b) == 0x01098970u && vm_read32(b + 0xCu) == e.gate) { type = vm_read32(b + 0x20u); rec = b; }
        fprintf(stderr, "[gate]   %9.3f ms ago: thread %u %s %08X, %08X  %X/%X\n", now - e.ms, e.tid, K[e.kind % 9], e.gate, e.lr, rec, type); } }
}
/* Who waits for a gate looked every 60 us whether it was open; now the one who opens it wakes them, by the gate word itself.
 * MSA_GATE_BELL=0: by looking, as it was; 2: both by turns of 2 s, to compare. */
static const int s_gate_bell = [] { const char* e = getenv("MSA_GATE_BELL"); return e && *e ? atoi(e) : 1; }();
static uint32_t s_gate_waits;
static bool gate_bell_on() { timespec t; return s_gate_bell == 2 ? (clock_gettime(CLOCK_MONOTONIC, &t), !(t.tv_sec / 2 & 1)) : s_gate_bell != 0; }
static void gate_opened(uint32_t x)
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (__atomic_load_n(&s_gate_waits, __ATOMIC_RELAXED)) syscall(SYS_futex, vm_base + x + 0xCu, FUTEX_WAKE_PRIVATE, 64, nullptr, nullptr, 0);
}
static void gate_sleep(uint32_t word, long us)           /* until the word changes or somebody opens the gate; a while at most */
{
    const uint32_t shut = __builtin_bswap32(1u); auto* const w = (uint32_t*)(vm_base + word);
    for (int i = 0; i < 40; i++) { if (__atomic_load_n(w, __ATOMIC_ACQUIRE) != shut) return; __builtin_ia32_pause(); }
    const timespec to = { 0, us * 1000 };
    __atomic_fetch_add(&s_gate_waits, 1u, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, w, FUTEX_WAIT_PRIVATE, shut, &to, nullptr, 0);
    __atomic_fetch_sub(&s_gate_waits, 1u, __ATOMIC_SEQ_CST);
}
static void gate_set(ppu_context* ctx)
{
    static const bool fix = !getenv("MSA_GATE_FIX") || atoi(getenv("MSA_GATE_FIX"));
    /* MSA_GATE_DELAY_US=<n>: hold every opening back, to provoke the race. */
    static const int delay = getenv("MSA_GATE_DELAY_US") ? atoi(getenv("MSA_GATE_DELAY_US")) : 0;
    if (delay > 0 && ((uint32_t)ctx->gpr[4] & 0xFF)) std::this_thread::sleep_for(std::chrono::microseconds(delay));
    const uint32_t x = (uint32_t)ctx->gpr[3];
    const uint64_t lr = ctx->lr;
    if (!fix || ((uint32_t)ctx->gpr[4] & 0xFF)) { gate_note(ctx, x, 2, (uint32_t)lr); func_00E9B9DC(ctx); if (s_gate_bell) gate_opened(x); gate_note(ctx, x, 3, (uint32_t)lr); return; }
    gate_note(ctx, x, 0, (uint32_t)lr); bool said = false;
    const auto t0 = std::chrono::steady_clock::now();
    unsigned seen = 0;
    for (unsigned tries = 0;; tries++) {
        ctx->gpr[3] = x + 8; ctx->gpr[4] = 0;
        ctx->lr = 0x00E9BA0C; func_0063C1D4(ctx);                    /* guard */
        ctx->reserve_addr = x + 0xC; ctx->reserve_value = 0;         /* lwarx */
        const bool busy = vm_read32(x + 0xC) != 0;                   /* else a failed stwcx.: just retry */
        const bool closed = !busy && ppu_stwcx32(x + 0xC, 0, 1);
        if (busy) seen++;
        ctx->gpr[3] = x + 8;
        ctx->lr = 0x00E9BA34; func_0063C2F4(ctx);
        if (closed) {
            gate_note(ctx, x, 1, (uint32_t)lr);
            static std::atomic<int> n{0};
            if (seen && n++ < 100)
                fprintf(stderr, "[gate-fix] gate 0x%08X was still closed for %.2f ms (tid=%u lr=0x%08X)\n", x,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
                        (unsigned)ctx->thread_id, (uint32_t)lr);
            break;
        }
        if (busy) { if (gate_bell_on()) gate_sleep(x + 0xCu, 250); else std::this_thread::sleep_for(std::chrono::microseconds(tries < 20 ? 20 : 250)); }
        if (!said && std::chrono::steady_clock::now() - t0 > std::chrono::seconds(1)) { said = true; gate_say(x); }
    }
    ctx->lr = lr;
}

/* PS3_GATE_TRACE=1: log the title's spinlock "gate" objects (vtable 0x01098A08: +8 guard, +0xC gate
 * word; vtbl+0x08 = func_00E9B97C wait-until-open, vtbl+0x0C = func_00E9B9DC(open?1:close)). The main
 * thread was found waiting forever on one whose name reads "/livery...". */
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
static void gate_name(uint32_t x, char* out)
{
    for (int i = 0; i < 24; i++) { uint8_t c = vm_base[x + 0x10 + i]; out[i] = (c >= 32 && c < 127) ? (char)c : '.'; }
    out[24] = 0;
}
static std::atomic<int> s_gate_n{0};
static unsigned host_tid() { return (unsigned)(std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xFFFF); }
static void gate_wait_hook(ppu_context* ctx)
{
    const uint32_t x = (uint32_t)ctx->gpr[3], lr = (uint32_t)ctx->lr;
    char nm[25]; gate_name(x, nm);
    const int n = s_gate_n++;
    if (n < 3000) fprintf(stderr, "[gate] #%d WAIT  x=0x%08X gate=%u lr=0x%08X tid=%u '%s'\n", n, x, vm_read32(x + 0xC), lr, (unsigned)ctx->thread_id, nm);
    func_00E9B97C(ctx);
}
static void gate_set_hook(ppu_context* ctx)
{
    const uint32_t x = (uint32_t)ctx->gpr[3], lr = (uint32_t)ctx->lr, open = (uint32_t)ctx->gpr[4] & 0xFF;
    char nm[25]; gate_name(x, nm);
    const int n = s_gate_n++;
    if (n < 3000) fprintf(stderr, "[gate] #%d %s x=0x%08X gate=%u lr=0x%08X tid=%u '%s'\n", n, open ? "OPEN " : "CLOSE", x, vm_read32(x + 0xC), lr, (unsigned)ctx->thread_id, nm);
    /* From job start (0x639FDC, lr 0x63A020) / job complete (0x63A3C4, lr 0x63A3FC) r31 = the job. */
    if (n < 3000 && (lr == 0x0063A020u || lr == 0x0063A3FCu)) {
        const uint32_t job = (uint32_t)ctx->gpr[31];
        fprintf(stderr, "[gate]   job=0x%08X vtbl=0x%08X:", job, vm_read32(job));
        for (int i = 0; i < 0x50; i += 4) fprintf(stderr, "%s%08X", (i % 16) ? " " : "\n[gate]     ", vm_read32(job + i));
        fprintf(stderr, "\n");
    }
    gate_set(ctx);
}
/* EvoJob queue push (vtbl slot of 0x010989C8 -> 0x0063B5E8) and the job semaphore's
 * wait/post (vtable 0x01098A7C: +8 wait 0xE9BD0C, +0x10 post 0xE9BDA8). */
static void evo_push_hook(ppu_context* ctx)
{
    const int n = s_gate_n++;
    if (n < 3000) fprintf(stderr, "[gate] #%d EVOPUSH this=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X lr=0x%08X tid=%u\n", n,
                          (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->gpr[6],
                          (uint32_t)ctx->lr, (unsigned)ctx->thread_id);
    func_0063B5E8(ctx);
}
static void evo_sempost_hook(ppu_context* ctx)
{
    const int n = s_gate_n++;
    if (n < 3000) fprintf(stderr, "[gate] #%d SEMPOST obj=0x%08X sem=%u lr=0x%08X tid=%u\n", n,
                          (uint32_t)ctx->gpr[3], vm_read32((uint32_t)ctx->gpr[3] + 8), (uint32_t)ctx->lr, (unsigned)ctx->thread_id);
    func_00E9BDA8(ctx);
}

/* EvoJob worker class (vtable 0x010989B8): log every slot call. */
static void evo_slot_0063B084(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d EVOSLOT 0063B084 this=0x%08X r4=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_0063B084(ctx); }
static void evo_slot_0063B22C(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d EVOSLOT 0063B22C this=0x%08X r4=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_0063B22C(ctx); }
static void evo_slot_0063B26C(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d EVOSLOT 0063B26C this=0x%08X r4=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_0063B26C(ctx); }
static void evo_slot_0063B768(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d EVOSLOT 0063B768 this=0x%08X r4=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_0063B768(ctx); }
static void evo_slot_0063B7A0(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d EVOSLOT 0063B7A0 this=0x%08X r4=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_0063B7A0(ctx); }
static void evo_slot_0063B7F4(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d EVOSLOT 0063B7F4 this=0x%08X r4=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_0063B7F4(ctx); }
static void evo_slot_0063B800(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d EVOSLOT 0063B800 this=0x%08X r4=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_0063B800(ctx); }
static void evo_slot_0063B848(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d EVOSLOT 0063B848 this=0x%08X r4=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_0063B848(ctx); }

/* SPU (Wws) job worker class (vtable 0x01098900): log every slot call. */
static void spuw_slot_00638EEC(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 00638EEC this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_00638EEC(ctx); }
static void spuw_slot_00638F2C(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 00638F2C this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_00638F2C(ctx); }
static void spuw_slot_00639614(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 00639614 this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_00639614(ctx); }
static void spuw_slot_00639798(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 00639798 this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_00639798(ctx); }
static void spuw_slot_00639948(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 00639948 this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_00639948(ctx); }
static void spuw_slot_00639988(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 00639988 this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_00639988(ctx); }
static void spuw_slot_006399E4(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 006399E4 this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_006399E4(ctx); }
static void spuw_slot_006399F0(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 006399F0 this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_006399F0(ctx); }
static void spuw_slot_00639A50(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 00639A50 this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_00639A50(ctx); }
static void spuw_slot_00639A8C(ppu_context* ctx) { const int n = s_gate_n++; if (n < 3000) fprintf(stderr, "[gate] #%d SPUWSLOT 00639A8C this=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X tid=%u\n", n, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr, (unsigned)ctx->thread_id); func_00639A8C(ctx); }

/* 01.06 front-end state. At this particular call site the original
 * 33333 us tick races ahead if we present at 60 Hz. Correct only the
 * argument passed to this update; never elide its other side effects. */
extern "C" unsigned cellGcm_flip_request_count(void);

static void menu_update(ppu_context* ctx)
{
    if (ctx->lr == 0x0058DC60u && ctx->thread_id == 1) {
        using Clock = std::chrono::steady_clock;
        const auto now = Clock::now();
        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            now.time_since_epoch()).count();
        const auto raw = ctx->fpr[1];
        static thread_local msa::MenuClock pacing;
        const auto object = static_cast<uint32_t>(ctx->gpr[3]);
        ctx->fpr[1] = pacing.step(object, raw, now_ns);

        static const bool trace = getenv("MSA_MENU_TRACE") && atoi(getenv("MSA_MENU_TRACE"));
        if (trace) {
            const auto flip = cellGcm_flip_request_count();
            struct Trace {
                Clock::time_point previous;
                Clock::time_point start;
                Clock::time_point legacy_start;
                uint32_t object = 0;
                unsigned last_flip = 0;
                unsigned count = 0, duplicates = 0, gaps = 0, unmatched = 0;
                unsigned legacy_count = 0;
                bool consecutive = false;
                double raw_sum = 0, applied_sum = 0, legacy_sim = 0;
            };
            static thread_local Trace stats;
            const bool have_previous = stats.previous != Clock::time_point{};
            const bool same_object = have_previous && object == stats.object;
            if (!same_object) {
                stats = {};
                stats.start = now;
                stats.object = object;
            } else {
                const auto advance = flip - stats.last_flip;
                stats.duplicates += advance == 0;
                stats.gaps += advance > 1;
                stats.unmatched += raw != msa::menu_original_dt;
                ++stats.count;
                if (std::isfinite(raw)) stats.raw_sum += raw;
                if (std::isfinite(ctx->fpr[1])) stats.applied_sum += ctx->fpr[1];
                const double wall = std::chrono::duration<double>(now - stats.start).count();
                if (wall >= 2.0) {
                    fprintf(stderr, "[menu-rate] flip=%u calls=%u duplicate=%u gap=%u unmatched=%u raw=%.6f sim=%.6f wall=%.6f\n",
                            flip, stats.count, stats.duplicates, stats.gaps,
                            stats.unmatched, stats.raw_sum, stats.applied_sum, wall);
                    stats.start = now;
                    stats.count = stats.duplicates = stats.gaps = stats.unmatched = 0;
                    stats.raw_sum = stats.applied_sum = 0;
                }
            }
            // Keep existing reports for tools/dev/check_menu_clock.py.
            const bool step = same_object && flip == stats.last_flip + 1u &&
                              raw == msa::menu_original_dt;
            if (!(step && stats.consecutive)) {
                stats.legacy_count = 0;
                stats.legacy_sim = 0;
                stats.legacy_start = now;
            } else {
                stats.legacy_sim += ctx->fpr[1];
                if (++stats.legacy_count % 120 == 0)
                    fprintf(stderr, "[menu] flip=%u ticks=%u raw=%.7f dt=%.7f sim=%.3f wall=%.3f\n",
                            flip, stats.legacy_count, raw, ctx->fpr[1], stats.legacy_sim,
                            std::chrono::duration<double>(now - stats.legacy_start).count());
            }
            stats.previous = now;
            stats.last_flip = flip;
            stats.consecutive = step;
        }
    }
    func_001C0A7C(ctx);
}

static uint32_t nid_of(const char* name) { return ps3_compute_nid(name); }

/* Switches of the edits tools/patch_fps.py makes in the lifted code (RPCS3's game patches for 01.06). */
static int msa_env(const char* n, int dflt) { const char* e = getenv(n); return e && *e ? atoi(e) != 0 : dflt; }
extern "C" { int g_msa_unlock_fps = msa_env("MSA_UNLOCK_FPS", 1), g_msa_no_dynres = !msa_env("MSA_DYNAMIC_RES", 0),
                 g_msa_no_blur = !msa_env("MSA_MOTION_BLUR", 1), g_msa_no_ssao = !msa_env("MSA_SSAO", 1), g_msa_no_mlaa = !msa_env("MSA_MLAA", 1); }

extern "C" { extern int g_spu_mfc_quick, g_msa_thumb_sync, g_ps3_try; }
/* MSA_AB=name[,after s[,phase ms]] flips one switch back and forth in a running scene and prints what a
 * frame costs with it at 0 and at 1: the only comparison the scene, the clock and the heat cannot bias. */
static void msa_ab_start()
{
    const char* e = getenv("MSA_AB"); if (!e || !*e) return;
    static const struct { const char* n; int* v; } tab[] = { {"unlock_fps", &g_msa_unlock_fps}, {"no_dynres", &g_msa_no_dynres},
        {"no_blur", &g_msa_no_blur}, {"no_ssao", &g_msa_no_ssao}, {"no_mlaa", &g_msa_no_mlaa},
        {"mfc_quick", &g_spu_mfc_quick}, {"thumb_sync", &g_msa_thumb_sync},
        {"try", &g_ps3_try} /* whatever is being tried out: the runtime asks for it */ };
    char name[32] = ""; int after = 100, phase = 500; sscanf(e, "%31[^,],%d,%d", name, &after, &phase);
    int* v = nullptr; for (const auto& t : tab) if (!strcmp(t.n, name)) v = t.v;
    if (!v) { fprintf(stderr, "[ab] no switch %s\n", name); return; }
    std::thread([v, after, phase] {
        const auto cpu = [] { timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t); return t.tv_sec * 1e3 + t.tv_nsec * 1e-6; };
        const auto wall = [] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
        std::this_thread::sleep_for(std::chrono::seconds(after));
        double c[2] = {}, w[2] = {}, gc[2] = {}, sum = 0, sq = 0; unsigned f[2] = {}, gf[2] = {}, n = 0;
        for (int i = 0;; ++i) {
            const int k = (i ^ (i >> 1)) & 1;      /* 0 1 1 0: a steady drift of the scene cancels out */
            *v = k; std::this_thread::sleep_for(std::chrono::milliseconds(70));
            const double c0 = cpu(), w0 = wall(); const unsigned f0 = cellGcm_flip_request_count();
            std::this_thread::sleep_for(std::chrono::milliseconds(phase));
            const double dc = cpu() - c0; const unsigned df = cellGcm_flip_request_count() - f0;
            c[k] += dc; w[k] += wall() - w0; f[k] += df; gc[k] += dc; gf[k] += df;
            if ((i & 3) != 3) continue;
            if (gf[0] && gf[1]) { const double r = 100 * (gc[1] / gf[1] / (gc[0] / gf[0]) - 1); sum += r; sq += r * r; ++n; }
            gc[0] = gc[1] = 0; gf[0] = gf[1] = 0;
            if (n > 1 && (i & 15) == 15)
                fprintf(stderr, "[ab] 0: %.1f cpu ms/frame %.1f fps | 1: %.1f cpu ms/frame %.1f fps | cpu %+.1f%% +- %.1f\n",
                        c[0] / f[0], 1e3 * f[0] / w[0], c[1] / f[1], 1e3 * f[1] / w[1], sum / n,
                        sqrt((sq / n - sum / n * (sum / n)) / (n - 1)));
        }
    }).detach();
}

/* The far shadow layers every second frame (MSA_SHADOW_HOLD).
 *
 * The sun's shadow map is one picture of four layers, by the distance from the camera: to 14, 33, 106 and 450 m. The game
 * fits them to the camera with a margin and then leaves them where they are for as long as the camera stays inside (0x00705F28);
 * all it changes from frame to frame is the matrix that carries the camera's own movement. So a layer drawn a frame ago
 * is still the right one, and only what moves in it is a frame late. The console draws a frame every 1/30 s; here there are 60 of
 * them, and two thirds of the draws of a frame are shadows, so the two far layers take turns: each is drawn 30 times a
 * second, as on the console, and the near ones every frame.
 *
 * The manager's methods: 0x007060B0 sets the layers up (at the end of a frame, for the next one), 0x00705DF8 answers layer i's
 * view, 0x00706450 makes layer i the target and answers its view, 0x00706BC0 ends it. The game asks the first of them for the
 * views whose visibility and draw lists the SPUs are to work out (0x00439588, 0x00439E70) and the second one for drawing; both
 * answer none when shadows are off, and the callers go on to the next. So a layer that rests is answered the same way, and the SPUs
 * have none of its work either. It is decided once a frame, in the first method, and a layer rests only when the numbers it was drawn with
 * are still the current ones: the light's matrix (+0x30), the layer's scale (+0x2C0) and offset (+0x300).
 * Layer 3 begins 106 m away: it is drawn every fourth frame (MSA_SHADOW_FAR=2: every second).
 * 0: every layer every frame, 1: layer 3 rests, 2: layers 2 and 3 in turns, 3: layers 1 to 3. Unset, it is 2, and 3 for as long as
 * the game cannot keep 60 frames a second (layer 1 begins 14 m away, and a rival's shadow there may be a frame late); with a limit of
 * 30 frames a second it is 0, as on the console. */
static const int s_shadow_hold = [] {
    const char* e = getenv("MSA_SHADOW_HOLD"); if (e && *e) return atoi(e);
    const char* l = getenv("PS3_FPS_LIMIT"); const int fps = l ? atoi(l) : 0;
    return fps > 0 && fps < 45 ? 0 : -1;
}();
extern "C" int ps3_try(int);
static int shadow_hold_now(double now)
{
    if (s_shadow_hold >= 0) return s_shadow_hold;
    static double last, ema = 1 / 60., since, wait = 2; static int hold = 2;
    const double d = now - last; last = now;
    if (d > 0 && d < 0.1) ema += (d - ema) / 16;
    if (hold == 2 && ema > (ps3_try(6) ? 0.0171 : 0.0178)) { wait = now - since < 3 ? fmin(wait * 2, 20) : 2; hold = 3; since = now; }
    else if (hold == 3 && ema < (ps3_try(6) ? 0.0168 : 0.0170) && now - since > wait) { hold = 2; since = now; }
    return hold;
}
static const int s_shadow_turns = [] { const char* e = getenv("MSA_SHADOW_TURNS"); return e ? atoi(e) : 0; }();   /* on and off, so many seconds each: for measuring */
extern "C" int ps3_try(int);
static const uint32_t s_shadow_far = [] { const char* e = getenv("MSA_SHADOW_FAR"); const int v = e ? atoi(e) : 4; return v == 2 ? 2u : 4u; }();
static struct { uint32_t key[24]; uint32_t frame; bool rest; } s_shadow[4];
static uint32_t s_shadow_mgr, s_shadow_frame, s_shadow_rested, s_shadow_drawn, s_shadow_moved;
static bool s_shadow_none;
static void shadow_key(uint32_t mgr, uint32_t k, uint32_t* key)
{
    for (int i = 0; i < 16; i++) key[i] = vm_read32(mgr + 0x30 + 4 * i);
    for (int i = 0; i < 4; i++) { key[16 + i] = vm_read32(mgr + 0x2C0 + 16 * k + 4 * i); key[20 + i] = vm_read32(mgr + 0x300 + 16 * k + 4 * i); }
}
static void fm_mark(const char* n);
static void late_finish(ppu_context* ctx); static void late_look();
static bool s_late_race;
static void shadow_setup(ppu_context* ctx)
{
    fm_mark("shadow"); late_look();
    late_finish(ctx); s_late_race = true;
    const uint32_t mgr = (uint32_t)ctx->gpr[3];
    func_007060B0(ctx);
    if (mgr != s_shadow_mgr) { memset(s_shadow, 0, sizeof s_shadow); s_shadow_mgr = mgr; }      /* another race, or a second camera: nothing rests */
    s_shadow_frame++;
    timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    int hold = shadow_hold_now((double)t.tv_sec + t.tv_nsec * 1e-9);
    if (s_shadow_turns && (t.tv_sec / s_shadow_turns & 1)) hold = 0;
    for (uint32_t k = 0; k < 4; k++) {
        const uint32_t every = k == 3 && ps3_try(9) ? s_shadow_far : 2u;       /* odd and even frames as before: layer 3 takes every other of its turns */
        const bool turn = (int)k > 3 - hold && (s_shadow_frame + k) % every && s_shadow[k].frame && s_shadow_frame - s_shadow[k].frame < every;
        uint32_t key[24]; if (turn) shadow_key(mgr, k, key);
        s_shadow[k].rest = turn && !memcmp(key, s_shadow[k].key, sizeof key);
        if (turn && !s_shadow[k].rest) s_shadow_moved++;
    }
    static const bool log = getenv("MSA_SHADOW_LOG") != nullptr;
    if (log && s_shadow_frame % 300 == 0) fprintf(stderr, "[shadow] frame %u: layers drawn %u, rested %u (level %d now), %u could not because the light's view had moved\n",
                                                  s_shadow_frame, s_shadow_drawn, s_shadow_rested, hold, s_shadow_moved);
}
static bool shadow_rests(uint32_t mgr, uint32_t k) { return k < 4 && mgr == s_shadow_mgr && s_shadow[k].rest; }
static void shadow_layer(ppu_context* ctx)
{
    const uint32_t lr = (uint32_t)ctx->lr;
    if ((lr == 0x00439588u || lr == 0x00439E70u) && shadow_rests((uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5])) { vm_write32((uint32_t)ctx->gpr[3], 0); return; }
    func_00705DF8(ctx);
}
static void shadow_view(ppu_context* ctx)
{
    const uint32_t mgr = (uint32_t)ctx->gpr[4], k = (uint32_t)ctx->gpr[5];
    s_shadow_none = shadow_rests(mgr, k);
    if (s_shadow_none) { vm_write32((uint32_t)ctx->gpr[3], 0); s_shadow_rested++; return; }
    if (k < 4 && mgr == s_shadow_mgr) { shadow_key(mgr, k, s_shadow[k].key); s_shadow[k].frame = s_shadow_frame; s_shadow_drawn++; }
    func_00706450(ctx);
}
static void shadow_view_end(ppu_context* ctx) { if (s_shadow_none) { s_shadow_none = false; return; } func_00706BC0(ctx); }

extern "C" void spu_jobhaz_frame(void); extern "C" void spu_jobhaz_add(uint32_t, uint32_t);
/* The next frame begins while the last render jobs of this one still run (MSA_FRAME_LATE).
 *
 * A frame ends in func_0067DF0C: it asks the SPUs for nothing more, then func_0067DC64 sleeps until as many render jobs are done
 * (+0x2700) as were given out (+0x5C0), and clears the counters and lists for the next frame. While the tower falls on "Асы в
 * небе" that is 7 ms of 33 in which the main thread does nothing. The next frame gives its first render job out some 12 ms in,
 * after the shadows have been set up, and PS3_JOBHAZ shows that nothing those jobs read is written before that, but for the four
 * wheels' angles and what they are all given to begin with (env_turn). So the sleep and the clearing are put off to that point: the setting up of the shadows, or the next job given
 * out, or the next end of a frame, whichever comes first. Only in frames of a race (the one before set shadows up).
 * MSA_FRAME_LATE=0: wait at the end of the frame, as the game does. MSA_FRAME_LATE_TURNS=<s>: on and off in turns, for measuring. */
static const int s_late_on = [] { const char* e = getenv("MSA_FRAME_LATE"); return e && *e ? atoi(e) : 1; }();
static const int s_late_turns = [] { const char* e = getenv("MSA_FRAME_LATE_TURNS"); return e ? atoi(e) : 0; }();
extern "C" void ps3_indirect_call(ppu_context* ctx);
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);   /* ppu_recomp: cross-fragment chain */
#define DRAIN_TRAMPOLINE(ctx) while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = nullptr; tf(ctx); }
extern "C" void cellGcm_parts_open(uint32_t half, uint32_t base, uint32_t bytes); extern "C" void cellGcm_parts_end(uint32_t half, uint32_t done_ea, uint32_t given_ea); extern "C" void cellGcm_parts_done(uint32_t half); extern "C" uint32_t cellGcm_part_mark(uint32_t half); extern "C" uint32_t cellGcm_flips_ahead(void); extern "C" void cellGcm_parts_stat(uint32_t*, uint32_t*, uint32_t*, uint64_t*);
extern "C" void cellGcm_hold_put(uint32_t done_ea, uint32_t given_ea); extern "C" void cellGcm_hold_put_end(void);
static uint32_t s_late_mgr, s_parts_half; static bool s_parts_open; static uint32_t s_late_n, s_late_waits;
/* Between frames the game empties every batch of SPU jobs it has done with (func_00637B68): the batch forgets its jobs and gives the
 * memory of their records back. It asks nothing, for the end of the frame has waited for all of them. Put off as above, that wait is
 * still to come: a batch of three render jobs that the thread which feeds the SPUs (it looks every 50 us) had not taken yet was emptied
 * under its hands, went through with no jobs in it, and the wait never ended - the hang at the start of a race, once in some fifty.
 * So a batch that is not through is left as it is (the upper half of +0x30: 1 when through, 0x8000 from its beginning until it is
 * taken, then the jobs to come + 2) and emptied after the wait, in late_finish.
 * Its records stay its own until then as well: given back at once, they were written over by the next batch's while an SPU had yet to
 * read them, a job was run twice and another never, and a batch's gate stayed shut (seen with MSA_BATCH_LAG=1500, two races of two).
 * The records come from 4 MB that are handed out downwards from +8 and begun anew when nobody holds any (+0xC: how many do); a heavy
 * frame takes 2.3 MB and nothing looks whether there is room. With some held over the end of the frame that beginning does not come by
 * itself, so it is done here, and rec_place below keeps what is handed out clear of what is held. (Without that a block given back at
 * the very place we had got to moved it up again, over a neighbour that was still held: +8 grows when the last one is given back.)
 * MSA_BATCH_KEEP=0: empty them all, as it was. */
static const uint32_t REC_POOL = 0x01337E04u, REC_LOCK = 0x01337E10u;
static uint32_t s_left[64]; static int s_left_n; static uint32_t s_left_all, s_left_stuck, s_left_low = ~0u, s_left_held, s_left_more;
/* The records held, by address, highest first; with the pool's lock held (func_00638134 takes, func_006381F0 gives back). */
static struct { uint32_t at, n; } s_rec[2048]; static uint32_t s_rec_n, s_rec_over, s_rec_full;
static void rec_place(uint32_t pool, uint32_t n)
{
    const uint32_t size = vm_read32(pool + 4u), was = vm_read32(pool + 8u); uint32_t h = was;
    for (int round = 0; round < 2; round++, h = size) {
        for (uint32_t i = 0; i < s_rec_n && h >= n; i++) {
            if (s_rec[i].at >= h) continue;
            if (s_rec[i].at + s_rec[i].n <= h - n) break;
            h = s_rec[i].at;
        }
        if (h < n) continue;
        if (h != was) { vm_write32(pool + 8u, h); s_rec_over++; }
        return;
    }
    if (!s_rec_full++) fprintf(stderr, "[late] no room for %u bytes of job records: %u held\n", n, s_rec_n);
}
static void rec_took(uint32_t at, uint32_t n)
{
    if (s_rec_n == 2048) return;
    uint32_t i = s_rec_n++;
    for (; i && s_rec[i - 1].at < at; i--) s_rec[i] = s_rec[i - 1];
    s_rec[i] = { at, n };
}
static void rec_gave(uint32_t at)
{
    for (uint32_t i = 0; i < s_rec_n; i++) if (s_rec[i].at == at) { s_rec_n--; for (; i < s_rec_n; i++) s_rec[i] = s_rec[i + 1]; return; }
}
extern "C" void __real__Z13func_00F52854P11ppu_context(ppu_context*);
extern "C" void __wrap__Z13func_00F52854P11ppu_context(ppu_context* ctx)       /* takes a lock */
{
    const uint32_t back = (uint32_t)ctx->lr;
    __real__Z13func_00F52854P11ppu_context(ctx);
    if (back == 0x00638164u && (uint32_t)ctx->gpr[31] == vm_read32(REC_POOL)) rec_place((uint32_t)ctx->gpr[31], ((uint32_t)ctx->gpr[29] + 0x7Fu) & ~0x7Fu);
}
extern "C" void __real__Z13func_00F5265CP11ppu_context(ppu_context*);
extern "C" void __wrap__Z13func_00F5265CP11ppu_context(ppu_context* ctx)       /* gives it back */
{
    const uint32_t back = (uint32_t)ctx->lr;
    if ((back == 0x006381C8u || back == 0x00638274u) && (uint32_t)ctx->gpr[31] == vm_read32(REC_POOL)) {
        const uint32_t base = vm_read32(vm_read32(REC_POOL));
        if (back == 0x006381C8u) rec_took((uint32_t)ctx->gpr[30] - base, ((uint32_t)ctx->gpr[29] + 0x7Fu) & ~0x7Fu); else rec_gave((uint32_t)ctx->gpr[28] - base);
    }
    __real__Z13func_00F5265CP11ppu_context(ctx);
}
static uint32_t batch_left(uint32_t b) { return vm_read32(b + 0x30u) >> 16; }
static void batch_empty(ppu_context* ctx, uint32_t b) { ctx->gpr[3] = b; ctx->lr = 0x00637B9Cu; func_0063A31C(ctx); DRAIN_TRAMPOLINE(ctx); }
static void batches_empty(ppu_context* ctx)
{
    static const bool off = [] { const char* e = getenv("MSA_BATCH_KEEP"); return e && *e == '0'; }();
    if (!s_late_mgr || off) { func_00637B68(ctx); return; }
    const auto back = ctx->lr; const uint32_t mgr = (uint32_t)ctx->gpr[3]; const int before = s_left_n;
    for (uint32_t at = vm_read32(mgr + 0x4070u), end = vm_read32(mgr + 0x4074u); at < end; at += 4) {
        const uint32_t b = vm_read32(at);
        if (batch_left(b) == 1u) { batch_empty(ctx, b); continue; }
        gate_note(ctx, b, 4, vm_read32(b + 0x30u) | vm_read32(b + 0x20u)); gate_note(ctx, vm_read32(b + 4u), 4, vm_read32(b + 0x40u));
        if (s_left_n < 64) s_left[s_left_n++] = b; else s_left_more++;      /* its next beginning forgets the jobs in any case */
    }
    s_left_all += s_left_n - before;
    const uint32_t pool = vm_read32(REC_POOL), head = vm_read32(pool + 8u), held = vm_read32(pool + 0xCu);
    if (head < s_left_low) s_left_low = head;
    if (held > s_left_held) s_left_held = held;
    if (held) {
        ctx->gpr[3] = REC_LOCK; ctx->lr = 0x00637BCCu; func_00F52854(ctx); DRAIN_TRAMPOLINE(ctx);
        gate_note(ctx, held, 5, head); vm_write32(pool + 8u, vm_read32(pool + 4u));
        ctx->gpr[3] = REC_LOCK; ctx->lr = 0x00637BCCu; func_00F5265C(ctx); DRAIN_TRAMPOLINE(ctx);
    }
    ctx->lr = back;
}
/* The jobs are done; the SPU that ran the last one may be a moment from saying so to its batch. */
static void batches_left(ppu_context* ctx)
{
    for (int i = 0; i < s_left_n; i++) {
        for (int k = 0; k < 300 && batch_left(s_left[i]) != 1u && batch_left(s_left[i]) != 0x8000u; k++) usleep(10);
        if (batch_left(s_left[i]) == 1u) batch_empty(ctx, s_left[i]); else s_left_stuck++;
    }
    s_left_n = 0;
}

static void late_finish(ppu_context* ctx)
{
    if (!s_late_mgr) return;
    /* Called on the way into another function: its arguments stay as they are. */
    struct { decltype(ctx->gpr) g; decltype(ctx->fpr) f; decltype(ctx->vr) v; } was;
    memcpy(&was.g, &ctx->gpr, sizeof was.g); memcpy(&was.f, &ctx->fpr, sizeof was.f); memcpy(&was.v, &ctx->vr, sizeof was.v);
    const auto lr = ctx->lr; const auto ctr = ctx->ctr; const auto cr = ctx->cr; const auto xer = ctx->xer;
    const uint32_t mgr = s_late_mgr; s_late_mgr = 0;
    s_late_waits += vm_read32(mgr + 0x2700u) != vm_read32(mgr + 0x5C0u); gate_note(ctx, 0, 6, (uint32_t)lr);
    ctx->gpr[1] -= 0x90; vm_write64(ctx->gpr[1], ctx->gpr[1] + 0x90);
    ctx->gpr[3] = mgr; ctx->lr = 0x0067DF90u; func_0067DC64(ctx); DRAIN_TRAMPOLINE(ctx);
    gate_note(ctx, 0, 7, 0);
    if (s_left_n) batches_left(ctx); gate_note(ctx, 0, 8, 0);
    cellGcm_hold_put_end(); cellGcm_parts_done(s_parts_half);
    memcpy(&ctx->gpr, &was.g, sizeof was.g); memcpy(&ctx->fpr, &was.f, sizeof was.f); memcpy(&ctx->vr, &was.v, sizeof was.v);
    ctx->lr = lr; ctx->ctr = ctr; ctx->cr = cr; ctx->xer = xer;
}
/* MSA_FRAME_LATE_LOOK=1 (with MSA_FRAME_LATE=2, which waits as the game does): what of the cleared the next frame has used by the time shadows are set up. */
static uint32_t s_late_seen;
static void late_look()
{
    static const bool on = getenv("MSA_FRAME_LATE_LOOK") != nullptr; static uint32_t n;
    if (!on || !s_late_seen || ++n % 100 > 2) return;
    if (n < 5) {
        const uint32_t o = vm_read32(vm_read32(vm_read32(0x012ECE5Cu) + 0x298u) + 0xA8u), a = vm_read32(o + 0x14Cu), b = vm_read32(o + 0x150u), c = vm_read32(vm_read32(vm_read32(o + 4) + 0x3D4u));
        fprintf(stderr, "[late] scene %08X, 14C %08X (its counter %08X), 150 %08X, 3D4 %08X method %08X, renderer %08X, shadows %08X\n", o, a, vm_read32(a + 4), b, c, vm_read32(vm_read32(vm_read32(c) + 0x14u)), vm_read32(o + 4), s_shadow_mgr);
    }
    fprintf(stderr, "[late] at the shadows:");
    for (uint32_t o : { 0x5C0u, 0x5CCu, 0x2670u, 0x2674u, 0x2700u, 0x2710u, 0x2740u, 0x5D4u, 0x5C8u, 0x2F3Cu, 0x2730u, 0x2744u, 0x2F48u, 0x2F4Cu, 0x544u }) fprintf(stderr, " %X=%X", o, vm_read32(s_late_seen + o));
    fprintf(stderr, "\n");
}
/* What every render job is given to begin with (+0x25E4, 64 bytes: this frame's half of the command buffers, the time) is one block,
 * and func_0067D810 writes the next frame's into it a millisecond or two into that frame. A job that has not begun by then
 * would fill the wrong half. So there are two blocks, a frame each; the game's own is put back once there is no race. */
static uint32_t s_env_own, s_env_mine;
static void env_turn(ppu_context* ctx, uint32_t mgr, bool race)
{
    const uint32_t now = vm_read32(mgr + 0x25E4u);
    if (s_env_mine && now != s_env_own && now != s_env_mine) s_env_mine = 0;        /* another manager, and its heap with it */
    if (!race && !s_env_mine) return;
    const uint64_t r3 = ctx->gpr[3]; const auto lr = ctx->lr; ctx->gpr[1] -= 0x90; vm_write64(ctx->gpr[1], ctx->gpr[1] + 0x90);
    if (race && !s_env_mine) {
        func_0064C934(ctx); DRAIN_TRAMPOLINE(ctx);
        ctx->gpr[4] = 0x40; ctx->gpr[5] = 0x10; func_005C4F70(ctx); DRAIN_TRAMPOLINE(ctx);
        s_env_mine = (uint32_t)ctx->gpr[3]; s_env_own = now;
    }
    const uint32_t to = race && now == s_env_own ? s_env_mine : s_env_own;
    if (to && to != now) { for (uint32_t i = 0; i < 0x40; i += 4) vm_write32(to + i, vm_read32(now + i)); vm_write32(mgr + 0x25E4u, to); }
    if (!race) {
        func_0064C934(ctx); DRAIN_TRAMPOLINE(ctx);
        ctx->gpr[4] = s_env_mine; func_005C4FD0(ctx); DRAIN_TRAMPOLINE(ctx);
        s_env_mine = 0;
    }
    ctx->gpr[1] += 0x90; ctx->gpr[3] = r3; ctx->lr = lr;
}
/* The RSX, too, was let at the frame only after that sleep, and the jobs' parts of the command buffer say nothing of being ready
 * or not: without it whole buildings were missing from single frames. So the parts of a frame are marked before its first job is
 * given out (cellGcm_parts_open). MSA_FRAME_LATE_HOLD=1: keep the RSX waiting for all the jobs instead. */
static const bool s_late_hold = [] { const char* e = getenv("MSA_FRAME_LATE_HOLD"); return e && *e == '1'; }();
static uint32_t s_parts_behind;
static void late_issue(ppu_context* ctx)
{
    late_finish(ctx);
    const uint32_t mgr = (uint32_t)ctx->gpr[3];
    if (s_late_on == 1 && !s_late_hold && s_late_race && !s_parts_open && !vm_read32(mgr + 0x5C0u) && !vm_read32(mgr + 0x2670u)) {
        /* The RSX must be done with what this half held two frames ago: of the flips asked for only the last may be open. */
        for (int i = 0; cellGcm_flips_ahead() > 1 && i < 5000; i++) { if (!i) s_parts_behind++; usleep(20); }
        const uint32_t base = vm_read32(mgr + 0x2F30u), bytes = vm_read32(mgr + 0x5D8u);      /* of one half */
        static uint32_t told; if (told != bytes) { told = bytes; fprintf(stderr, "[late] parts at %08X, %X bytes\n", base, bytes); }
        if (base && !(base & 0x7Fu) && bytes >= 0x10000u && bytes <= 0x1000000u) { s_parts_half = vm_read32(mgr + 0x2F2Cu) & 1u; cellGcm_parts_open(s_parts_half, base, bytes); s_parts_open = true; }
    }
    const uint32_t first = vm_read32(mgr + 0x5C0u);
    func_00680DD8(ctx); DRAIN_TRAMPOLINE(ctx);
    if (s_parts_open)       /* the NOP of each job given out just now: a mark, unless the job has been there already */
        for (uint32_t k = first, end = vm_read32(mgr + 0x5C0u); k < end; k++) {
            const uint32_t at = vm_read32(vm_read32(mgr + 0x25E0u) + k * 0x1C0u + 0x194u);
            for (int i = 0; at && i < 1000; i++) {      /* lwarx, stwcx. */
                ctx->reserve_addr = at; ctx->reserve_value = vm_read32(at);
                if (ctx->reserve_value || ppu_stwcx32(at, 0, cellGcm_part_mark(s_parts_half))) break;
            }
        }
}
static void late_frame_end(ppu_context* ctx)
{
    late_finish(ctx);
    const uint32_t mgr = (uint32_t)ctx->gpr[3];
    const bool race = s_late_race, parts = s_parts_open; s_late_race = s_parts_open = false;
    s_late_seen = mgr; if (s_late_on == 2) { func_0067DF0C(ctx); return; }
    timespec t; if (s_late_turns) clock_gettime(CLOCK_MONOTONIC, &t);
    if (!race || (s_late_turns && (t.tv_sec / s_late_turns & 1))) { func_0067DF0C(ctx); DRAIN_TRAMPOLINE(ctx); if (parts) cellGcm_parts_done(s_parts_half); env_turn(ctx, mgr, race); return; }
    /* func_0067DF0C without its last call */
    const auto lr = ctx->lr; const uint64_t r29 = ctx->gpr[29], r30 = ctx->gpr[30], r31 = ctx->gpr[31];
    ctx->gpr[1] -= 0x90; vm_write64(ctx->gpr[1], ctx->gpr[1] + 0x90);
    vm_write8(mgr + 0x18u, 0); vm_write32(mgr + 0x14u, 0);
    ctx->gpr[3] = mgr + 0x10u; ctx->lr = 0x0067DF3Cu; func_006669E4(ctx); DRAIN_TRAMPOLINE(ctx);
    const auto method = [&](uint32_t obj, uint32_t at, uint32_t back) {
        ctx->gpr[3] = obj; ctx->ctr = vm_read32(vm_read32(vm_read32(obj) + at)); ctx->gpr[4] = ctx->ctr; ctx->lr = back;
        ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);
    };
    method(vm_read32(mgr + 0x2F78u), 0x1C, 0x0067DF54u);
    for (uint32_t k = 0; k < 2; k++) { ctx->gpr[3] = mgr + k * 0x30u + 0x3084u; ctx->lr = 0x0067DF60u; func_007E89A0(ctx); DRAIN_TRAMPOLINE(ctx); }
    ctx->lr = 0x0067DF74u; func_00661238(ctx); DRAIN_TRAMPOLINE(ctx);
    method((uint32_t)ctx->gpr[3], 0xC, 0x0067DF88u);
    ctx->gpr[1] += 0x90; ctx->gpr[29] = r29; ctx->gpr[30] = r30; ctx->gpr[31] = r31; ctx->lr = lr;
    env_turn(ctx, mgr, true);
    if (parts) cellGcm_parts_end(s_parts_half, mgr + 0x2700u, mgr + 0x5C0u); else cellGcm_hold_put(mgr + 0x2700u, mgr + 0x5C0u);
    s_late_mgr = mgr;
    static const bool log = getenv("MSA_FRAME_LATE_LOG") != nullptr;
    if (log && ++s_late_n % 300 == 0) { uint32_t w, m, l; uint64_t ns; cellGcm_parts_stat(&w, &m, &l, &ns);
        fprintf(stderr, "[late] 300 frames begun early, %u of them had to wait later on; the RSX waited for %.1f parts a frame, %.2f ms; %.1f empty; %u lost; %u times it was a frame behind; batches emptied after the wait: %u, not through even then %u, too many %u; at the end of a frame at least %u KB of records left, at most %u held; %u times something held was stepped over, %u times there was no room\n", s_late_waits, w / 300.0, ns / 3e8, m / 300.0, l, s_parts_behind, s_left_all, s_left_stuck, s_left_more, s_left_low >> 10, s_left_held, s_rec_over, s_rec_full); s_left_all = s_left_held = s_rec_over = 0; s_left_low = ~0u; s_late_waits = s_parts_behind = 0; }
}

static double fm_t0; static struct { const char* n; double t; } fm[400]; static int fm_n;
static double fm_now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec * 1e-6; }
static void fm_mark(const char* n) { if (fm_n < 400) fm[fm_n++] = { n, fm_now() - fm_t0 }; }
#define FM(a) static void fm_##a(ppu_context* ctx) { fm_mark(#a); func_##a(ctx); fm_mark("/" #a); }
FM(0044D7D4) FM(00B090F0) FM(00EBF9F0) FM(00EBFD30) FM(000D0E20) FM(00680DD8) FM(0044D0B4) FM(00E9B97C)
static void frame_jobs_wait(ppu_context* ctx)
{
    const uint32_t mgr = (uint32_t)ctx->gpr[3];
    fm_mark("end"); func_0067DF0C(ctx); fm_mark("/end"); spu_jobhaz_add(mgr + 0x5E0u, 0x2000u); spu_jobhaz_add(vm_read32(mgr + 0x25E4u), 0x40u); spu_jobhaz_frame();
    static int n, left = 14; static const std::string go = [] { std::string e = getenv("PS3_JOBHAZ"); return e.substr(0, e.find(':')); }();
    if (++n && left && !access(go.c_str(), F_OK)) { left--; fprintf(stderr, "[frame]"); for (int i = 0; i < fm_n; i++) fprintf(stderr, " %s %.2f", fm[i].n, fm[i].t); fprintf(stderr, "\n"); }
    fm_n = 0; fm_t0 = fm_now();
}

/* MSA_FRAME_LATE_AT=<n>, for finding what the overlap upsets: wait 1 at the end of 0044D0B4, 2 before 0044D7D4, 3 before 00E9B97C, 4 before 000D0E20, 5 after it. */
static const int s_late_at = [] { const char* e = getenv("MSA_FRAME_LATE_AT"); return e ? atoi(e) : 0; }();
static void at_0044D0B4(ppu_context* ctx) { func_0044D0B4(ctx); DRAIN_TRAMPOLINE(ctx); late_finish(ctx); }
static void at_0044D7D4(ppu_context* ctx) { late_finish(ctx); func_0044D7D4(ctx); }
static void at_00E9B97C(ppu_context* ctx) { late_finish(ctx); func_00E9B97C(ctx); }
static void at_000D0E20(ppu_context* ctx) { if (s_late_at == 4) late_finish(ctx); func_000D0E20(ctx); if (s_late_at == 5) { DRAIN_TRAMPOLINE(ctx); late_finish(ctx); } }
/* The thread that feeds the SPUs with batches (func_00637E3C) looks every 50 us, 100 in truth, whether one was submitted or is through.
 * A frame of a race goes through its hands six times or so one after the other (the test of MSA_BATCH_LAG: 1.5 ms more each time are
 * 9.5 ms a frame), and it looks 370 times a frame in all. So it is rung: by whoever submits a batch, and by the job that brings one to
 * "through" (the upper half of +0x30 is 2). A quarter of a millisecond without a ring and it looks by itself.
 * MSA_BATCH_BELL=0: by the clock, as it was; 2: both by turns of 2 s, to compare. */
static uint32_t s_bell, s_bell_heard, s_bell_sleeps, s_bell_mgr; static const int s_bell_on = [] { const char* e = getenv("MSA_BATCH_BELL"); return e && *e ? atoi(e) : 1; }();
static void bell_ring()
{
    __atomic_fetch_add(&s_bell, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_bell_sleeps, __ATOMIC_SEQ_CST)) syscall(SYS_futex, &s_bell, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}
static uint32_t s_bell_from, s_bell_to;                     /* the batches lie one after the other, 0x50 bytes each */
extern "C" void (*g_line_tap)(uint32_t); extern "C" uint32_t g_line_tap_lo, g_line_tap_n;
static void batch_changed(uint32_t line)
{
    uint32_t b = s_bell_from; if (line > b + 0x30u) b += (line - b - 0x30u + 0x4Fu) / 0x50u * 0x50u;
    for (; b < s_bell_to && b + 0x30u < line + 128u; b += 0x50u) if (batch_left(b) == 2u) { bell_ring(); return; }
}
static void batch_submit(ppu_context* ctx)
{
    const uint32_t mgr = (uint32_t)ctx->gpr[3], b = (uint32_t)ctx->gpr[4];
    func_00635EA4(ctx); DRAIN_TRAMPOLINE(ctx);
    if (!s_bell_to || mgr != s_bell_mgr || b < s_bell_from || b >= s_bell_to) {
        uint32_t lo = ~0u, hi = 0;
        for (uint32_t at = vm_read32(mgr + 0x4070u), end = vm_read32(mgr + 0x4074u); at < end; at += 4) { const uint32_t x = vm_read32(at); lo = std::min(lo, x); hi = std::max(hi, x + 0x50u); }
        if (hi && hi - lo < 0x40000u && lo <= b && b < hi && (b - lo) % 0x50u == 0) {
            g_line_tap_n = 0; std::atomic_thread_fence(std::memory_order_seq_cst);
            s_bell_from = lo; s_bell_to = hi; g_line_tap = batch_changed; g_line_tap_lo = lo & ~127u; g_line_tap_n = hi - (lo & ~127u); s_bell_mgr = mgr;
        }
    }
    bell_ring();
}
extern "C" volatile int g_ps3_tl; extern "C" void ps3_tl_mark(uint32_t lane, uint32_t kind, uint32_t val, uint32_t lr);
static int bell_wait(ppu_context* ctx, uint64_t usec)
{
    if (usec == 250 && s_gate_bell) {                       /* func_0063C1D4 has spun in vain for the word in r30: is it a gate's? */
        const uint32_t w = (uint32_t)ctx->gpr[30];
        if (w < 0x10000u || w >= 0xD0000000u || (w & 3u) || vm_read32(w - 0xCu) != 0x01098A08u || !gate_bell_on()) return 0;
        const bool tl = g_ps3_tl == 2;                      /* PS3_TIMELINE: the wait by the first two callers that are not the wait itself */
        if (tl) {
            uint32_t sp = (uint32_t)ctx->gpr[1], who[2] = { 0, 0 }; int n = 0;
            for (int k = 0; k < 10 && n < 2 && sp >= 0x10000u && sp < 0xFFFFFF00u; k++) {
                sp = vm_read32(sp + 4); if (sp < 0x10000u || sp >= 0xFFFFFF00u) break;
                const uint32_t at = vm_read32(sp + 0x14);
                if (at >= 0x10000u && at < 0x01000000u && !(at >= 0x0063C000u && at < 0x0063D000u) && !(at >= 0x00E9B000u && at < 0x00E9C000u)) who[n++] = at;
            }
            ps3_tl_mark(0x10000u + (uint32_t)ctx->thread_id, 'S', who[0], who[1]);
        }
        gate_sleep(w, 250);
        if (tl) ps3_tl_mark(0x10000u + (uint32_t)ctx->thread_id, 'E', 0, 0);
        return 1;
    }
    if (!s_bell_on || usec != 50 || !s_bell_mgr || (uint32_t)ctx->gpr[31] != s_bell_mgr) return 0;
    timespec t; if (s_bell_on == 2 && (clock_gettime(CLOCK_MONOTONIC, &t), t.tv_sec / 2 & 1)) return 0;
    const uint32_t n = vm_read32(s_bell_mgr + 0x204Cu);
    const uint32_t heard = s_bell_heard;
    for (uint32_t i = 0; i < n && i < 256u; i++) if (batch_left(vm_read32(s_bell_mgr + 0x2050u + 4u * i)) == 2u) { s_bell_heard = __atomic_load_n(&s_bell, __ATOMIC_SEQ_CST); return 1; }
    if (__atomic_load_n(&s_bell, __ATOMIC_SEQ_CST) == heard) {
        /* Every change it waits for rings; the look without a ring is for what nobody has thought of. It was every quarter of a
         * millisecond, 3 % of the whole program's time in the kernel. MSA_BATCH_BELL_US=<us>; MSA_BATCH_BELL_STATS=1: is it ever needed? */
        static const long us = [] { const char* e = getenv("MSA_BATCH_BELL_US"); return e && *e ? atol(e) : 1000l; }();
        static const bool stats = getenv("MSA_BATCH_BELL_STATS") != nullptr;
        const long wait = us * (n ? 1 : 4);
        const timespec to = { wait / 1000000, wait % 1000000 * 1000 };
        __atomic_store_n(&s_bell_sleeps, 1u, __ATOMIC_SEQ_CST);
        const long r = syscall(SYS_futex, &s_bell, FUTEX_WAIT_PRIVATE, heard, &to, nullptr, 0);
        __atomic_store_n(&s_bell_sleeps, 0u, __ATOMIC_RELAXED);
        if (stats) {
            static unsigned waits, out, missed, empty; static int64_t t0; timespec c; clock_gettime(CLOCK_MONOTONIC, &c);
            waits++; if (!n) empty++;
            if (r < 0 && errno == ETIMEDOUT && __atomic_load_n(&s_bell, __ATOMIC_SEQ_CST) == heard) {
                out++; if (vm_read32(s_bell_mgr + 0x204Cu) != n) missed++;
                else for (uint32_t i = 0; i < n && i < 256u; i++) if (batch_left(vm_read32(s_bell_mgr + 0x2050u + 4u * i)) == 2u) { missed++; break; }
            }
            if (c.tv_sec - t0 >= 5) { fprintf(stderr, "[bell] 5 s: %u waits, %u with nothing under way, %u ended by the clock, %u of these for a change nobody rang for\n", waits, empty, out, missed); waits = out = missed = empty = 0; t0 = c.tv_sec; }
        }
    }
    s_bell_heard = __atomic_load_n(&s_bell, __ATOMIC_SEQ_CST);
    return 1;
}
/* The order of the SPU jobs. One thread puts them in the queues (func_00639798: r4 which queue, r7 how many, r8 the jobs, 0x180
 * bytes each, the address of the program at +C). In a race it gives out, one after another: the drops on the lens (screenrush, three
 * of 2 ms), what hides what (occjob), smoke and dust (the particle fillers), what is seen (pvsjob) and the drawing (renderablejob).
 * The main thread waits for the middle ones and nobody for the drops until much later, so the drops are kept back until the frame's
 * first batches of drawing are in the queue (MSA_JOB_ORDER=<n>: n batches, 0: the game's order). Should those not come within 7 ms,
 * the thread that keeps them puts them in when it next sleeps or gives out anything. MSA_JOB_ORDER_TURNS=<s>: on and off in turns.
 * Only the one thread of the race that gives out the drops is touched, and its other jobs go straight through, no lock taken.
 * (All particles kept back until after the pvsjobs: tried, no gain - smoke is waited for right after them.) */
/* g_ps3_tl, ps3_tl_mark: above bell_wait */
extern "C" void (*volatile g_ppu_sleep_hook)(ppu_context*); extern "C" int (*volatile g_ppu_sleep_instead)(ppu_context*, uint64_t);
static const int s_order_n = [] { const char* e = getenv("MSA_JOB_ORDER"); return e && *e ? atoi(e) : 0; }();
static const int s_order_turns = [] { const char* e = getenv("MSA_JOB_ORDER_TURNS"); return e ? atoi(e) : 0; }();
struct JobPush { uint64_t r[8]; };
static JobPush s_kept[16]; static std::atomic<int> s_kept_n{0}; static uint32_t s_kept_tid; static int64_t s_kept_t;
static int s_draws; static uint32_t s_kept_all, s_kept_late, s_kept_times;
static int64_t push_ns() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ll + t.tv_nsec; }
static void push_real(ppu_context* ctx)
{
    if (g_ps3_tl == 2) ps3_tl_mark(0x30000u + (uint32_t)ctx->thread_id, 'K', (uint32_t)ctx->gpr[8], (uint32_t)ctx->gpr[7] << 8 | ((uint32_t)ctx->gpr[4] & 0xFFu));
    func_00639798(ctx); DRAIN_TRAMPOLINE(ctx);
}
static void push_kept(ppu_context* ctx)
{
    const int n = s_kept_n; if (!n) return;
    s_kept_n = 0;
    struct { decltype(ctx->gpr) g; decltype(ctx->fpr) f; decltype(ctx->vr) v; } was;
    memcpy(&was.g, &ctx->gpr, sizeof was.g); memcpy(&was.f, &ctx->fpr, sizeof was.f); memcpy(&was.v, &ctx->vr, sizeof was.v);
    const auto lr = ctx->lr; const auto ctr = ctx->ctr; const auto cr = ctx->cr; const auto xer = ctx->xer;
    ctx->gpr[1] -= 0x90; vm_write64(ctx->gpr[1], ctx->gpr[1] + 0x90);
    for (int i = 0; i < n; i++) { for (int k = 0; k < 8; k++) ctx->gpr[3 + k] = s_kept[i].r[k]; push_real(ctx); }
    memcpy(&ctx->gpr, &was.g, sizeof was.g); memcpy(&ctx->fpr, &was.f, sizeof was.f); memcpy(&ctx->vr, &was.v, sizeof was.v);
    ctx->lr = lr; ctx->ctr = ctr; ctx->cr = cr; ctx->xer = xer;
}
static void order_sleep(ppu_context* ctx)
{
    if (s_kept_n && s_kept_tid == (uint32_t)ctx->thread_id && push_ns() - s_kept_t > 7000000) { s_kept_late++; push_kept(ctx); }
}
static void jobs_push(ppu_context* ctx)
{
    const uint32_t code = s_order_n && (uint32_t)ctx->gpr[7] ? vm_read32((uint32_t)ctx->gpr[8] + 0xC) & ~0x7Fu : 0;
    if (code == 0x011C6700u && !(s_order_turns && (push_ns() / 1000000000 / s_order_turns & 1)) && s_kept_n < 16
        && (!s_kept_n || s_kept_tid == (uint32_t)ctx->thread_id)) {
        const int n = s_kept_n; JobPush& p = s_kept[n]; for (int k = 0; k < 8; k++) p.r[k] = ctx->gpr[3 + k];
        if (!n) { s_kept_t = push_ns(); s_kept_tid = (uint32_t)ctx->thread_id; s_draws = 0; s_kept_times++; }
        s_kept_n = n + 1; s_kept_all++;
        static const bool log = getenv("MSA_JOB_ORDER_LOG") != nullptr;
        if (log && !n && s_kept_times % 300 == 0) { fprintf(stderr, "[jobs] %.1f batches kept back a frame, %u times too long\n", s_kept_all / 300.0, s_kept_late); s_kept_all = s_kept_late = 0; }
        return;
    }
    push_real(ctx);
    if (s_kept_n && s_kept_tid == (uint32_t)ctx->thread_id) {
        if (code == 0x011DF600u) s_draws++;
        const bool late = push_ns() - s_kept_t > 7000000; s_kept_late += late;
        if (late || s_draws >= s_order_n) push_kept(ctx);
    }
}
/* The player's name on screen: func_002B6860 takes the PSN name, else the name kept in the save (option "online.psn_name", asked for
 * only when "online.psn_name_set" is true), else the console user's. Someone else's save so brings its owner's name along. With a
 * nick given (PS3_NP_ONLINE_ID, the launcher's) the question "is one kept?" is answered no, and the user's name, the nick, is shown.
 * The save itself is not changed. 002730E0 = the options' "read a bool" (this, name, out, default, user). */
static void option_bool(ppu_context* ctx)
{
    if ((uint32_t)ctx->gpr[4] == 0x00F6FCF4u && np_psnr_identity()) { vm_write8(ctx->gpr[5], 0); ctx->gpr[3] = 1; return; }
    func_002730E0(ctx);
}

void msa_osk_register();
void msa_wheel_register();
extern "C" void port_register_game_fixes(void)
{
    /* MSA_SKIP_INTRO=1: straight past the logo and the opening film. RPCS3's "Skip Intro" patch for 01.06 by "illusion"
     * (https://rpcs3.net/compatibility?patch): the menu files' attribute "ignoreinbuild" loses its name. */
    if (msa_env("MSA_SKIP_INTRO", 0)) {
        if (!memcmp(vm_base + 0x00F965D4, "ignoreinbuild", 14)) vm_base[0x00F965D4] = 0;
        else fprintf(stderr, "[port] MSA_SKIP_INTRO: not the executable this was made for\n");
    }
    ppu_register_function(0x002730E0u, option_bool);
    msa_wheel_register();
    if (s_order_n || getenv("PS3_TIMELINE")) { ppu_register_function(0x00639798u, jobs_push); g_ppu_sleep_hook = order_sleep; }
    switch (s_late_at) {
    case 1: ppu_register_function(0x0044D0B4u, at_0044D0B4); break;
    case 2: ppu_register_function(0x0044D7D4u, at_0044D7D4); break;
    case 3: ppu_register_function(0x00E9B97Cu, at_00E9B97C); break;
    case 4: case 5: ppu_register_function(0x000D0E20u, at_000D0E20); break;
    }
    /* MSA_BATCH_LAG=<us>, a test: the thread that takes the batches sleeps that much longer each time. With MSA_BATCH_KEEP=0 every race then hangs at its start. */
    if (getenv("MSA_BATCH_LAG")) g_ppu_sleep_hook = [](ppu_context* c) { static const int us = atoi(getenv("MSA_BATCH_LAG")); if (c->thread_id == 5) usleep(us); };
    if (!getenv("MSA_BATCH_LAG")) { if (s_bell_on) ppu_register_function(0x00635EA4u, batch_submit); g_ppu_sleep_instead = bell_wait; }
    if (s_late_on) { ppu_register_function(0x00637B68u, batches_empty); ppu_register_function(0x0067DF0Cu, late_frame_end); ppu_register_function(0x00680DD8u, late_issue); }
    if (getenv("PS3_JOBHAZ")) { ppu_register_function(0x0067DF0Cu, frame_jobs_wait);
#define FR(a) ppu_register_function(0x##a##u, fm_##a);
        FR(0044D7D4) FR(00B090F0) FR(00EBF9F0) FR(00EBFD30) FR(000D0E20) FR(00680DD8) FR(0044D0B4) FR(00E9B97C) }
    msa_ab_start();
    ppu_register_function(0x007060B0, shadow_setup); ppu_register_function(0x00705DF8, shadow_layer); ppu_register_function(0x00706450, shadow_view); ppu_register_function(0x00706BC0, shadow_view_end);
    if (!getenv("MSA_MENU_CLOCK") || atoi(getenv("MSA_MENU_CLOCK")))
        ppu_register_function(0x001C0A7Cu, menu_update);
    ppu_register_function(0x00E9B9DC, gate_set);
    if (getenv("PS3_GATE_TRACE")) { ppu_register_function(0x00E9B97C, gate_wait_hook); ppu_register_function(0x00E9B9DC, gate_set_hook);
                                    ppu_register_function(0x0063B5E8, evo_push_hook); ppu_register_function(0x00E9BDA8, evo_sempost_hook);
                                    ppu_register_function(0x0063B084, evo_slot_0063B084); ppu_register_function(0x0063B22C, evo_slot_0063B22C); ppu_register_function(0x0063B26C, evo_slot_0063B26C); ppu_register_function(0x0063B768, evo_slot_0063B768); ppu_register_function(0x0063B7A0, evo_slot_0063B7A0); ppu_register_function(0x0063B7F4, evo_slot_0063B7F4); ppu_register_function(0x0063B800, evo_slot_0063B800); ppu_register_function(0x0063B848, evo_slot_0063B848);
                                    ppu_register_function(0x00638EEC, spuw_slot_00638EEC); ppu_register_function(0x00638F2C, spuw_slot_00638F2C); ppu_register_function(0x00639614, spuw_slot_00639614); ppu_register_function(0x00639798, spuw_slot_00639798); ppu_register_function(0x00639948, spuw_slot_00639948); ppu_register_function(0x00639988, spuw_slot_00639988); ppu_register_function(0x006399E4, spuw_slot_006399E4); ppu_register_function(0x006399F0, spuw_slot_006399F0); ppu_register_function(0x00639A50, spuw_slot_00639A50); ppu_register_function(0x00639A8C, spuw_slot_00639A8C); }
    ps3_hle_register_ctx(nid_of("sys_mempool_create"),             "sys_mempool_create",             hle_sys_mempool_create);
    ps3_hle_register_ctx(nid_of("sys_mempool_destroy"),            "sys_mempool_destroy",            hle_sys_mempool_destroy);
    ps3_hle_register_ctx(nid_of("sys_mempool_free_block"),         "sys_mempool_free_block",         hle_sys_mempool_free_block);
    ps3_hle_register_ctx(nid_of("sys_mempool_try_allocate_block"), "sys_mempool_try_allocate_block", hle_sys_mempool_try_allocate_block);
    ps3_hle_register_ctx(nid_of("sys_mempool_allocate_block"),     "sys_mempool_allocate_block",     hle_sys_mempool_allocate_block);
    ps3_hle_register_ctx(nid_of("sys_mempool_get_count"),          "sys_mempool_get_count",          hle_sys_mempool_get_count);
    ps3_hle_register_ctx(0xF52639EAu, "cellGameBootCheck", hle_cellGameBootCheck);
    ps3_hle_register_ctx(0x571AFACAu, "cellSslCertificateLoader", hle_cellSslCertificateLoader);
    ps3_hle_register_ctx(0x9638F766u, "cellHttpInitCookie", hle_cellHttpInitCookie);
    if (getenv("PS3_MUSIC_TRACE")) {
#define MT(addr, slot) ppu_register_function(0x##addr, mt_##addr);
#include "music_trace.inc"
#undef MT
    }
    if (!getenv("PS3_NETCTL_ERROR"))
        ps3_hle_register_ctx(0x8B3EBA69u, "cellNetCtlGetState", hle_cellNetCtlGetState);
    ps3_hle_register_ctx(nid_of("cellUserInfoGetStat"), "cellUserInfoGetStat", hle_cellUserInfoGetStat);
    ps3_hle_register_ctx(0x59B1EDE1u, "cellGameGetHomeDataExportPath", hle_cellGameGetHomeDataExportPath);
    ps3_hle_register_ctx(0x8B5551A4u, "cellAdecOpenEx", hle_cellAdecOpenEx);
    msa_osk_register();                                    /* osk.cpp */
}

#if (defined(__linux__) || defined(PS3_MINGW)) && defined(PS3RECOMP_RSX_VULKAN)
/* BCUS98242 01.06: 00681154 sets up an in-place MLAA job (007E8854),
 * then calls 007E89EC to wake its SPU workers. Once NV3089 composites
 * directly, this copy of the scene is stale and its pixels are discarded.
 * Complete only that job, before signalling any workers. Keep the original
 * setup and the game's wait on object+0x2c, including for the other eye. */
extern "C" uint32_t cellGcm_gpu_scene_ea(void);
extern "C" void __real__Z13func_007E89ECP11ppu_context(ppu_context*);
/* The five workers end a frame at a barrier: the last to come sends the others a signal each, and the first of them to wake
 * tells the PPU that the frame is done. A signal is one bit. When the host takes the core away from the sender halfway, the
 * next kick reaches a worker that has not got its barrier signal yet, the two become one, and the worker sleeps through the
 * new frame while the others wait for it at the barrier for ever. An SPU is never interrupted like that. So: kick when
 * everybody is back and asleep, which they nearly always are. */
static void mlaa_wait_quiet(uint32_t ts)
{
    if (!ts || (ts & 127u)) return;
    for (int i = 0; i < 2000; i++) {
        const uint32_t busy = vm_read32(ts) | vm_read32(ts + 0x10) | vm_read32(ts + 0x20) | vm_read32(ts + 0x40);
        if (!busy && vm_read32(ts + 0x50) == vm_read32(ts + 0x30)) return;
        std::this_thread::sleep_for(std::chrono::microseconds(25));
    }
    static int told = 0;
    if (told++ < 4) fprintf(stderr, "[mlaa] task set 0x%08X is still busy after 2000 looks\n", ts);
}
extern "C" void __wrap__Z13func_007E89ECP11ppu_context(ppu_context* ctx)
{
    static const bool skip = !getenv("MSA_SKIP_MLAA") || atoi(getenv("MSA_SKIP_MLAA"));
    const uint32_t obj = (uint32_t)ctx->gpr[3];
    if (skip && ctx->lr == 0x00681230 && vm_read32(obj)) {
        const uint32_t job = vm_read32(obj + 0x14);
        const uint32_t input = vm_read32(job + 0x0c);
        const uint32_t output = vm_read32(job + 0x10);
        const uint32_t scene = cellGcm_gpu_scene_ea();
        if (scene && input == scene && output == scene && vm_read32(job + 8) == obj + 0x2c &&
            vm_read16(job + 0x1c) > 640 && vm_read16(job + 0x1c) <= 1280 && vm_read16(job + 0x20) == 5120) {
            static const bool logged = (fprintf(stderr, "[mlaa] GPU scene, skipping redundant SPU filter\n"), true);
            (void)logged;
            vm_write32(obj + 0x2c, 1);
            return;
        }
    }
    if (skip && ctx->lr == 0x00681230 && vm_read32(obj)) {
        static uint32_t said = 0;
        const uint32_t job = vm_read32(obj + 0x14), scene = cellGcm_gpu_scene_ea();
        if (scene && said != scene && scene != 1) {
            said = scene;
            fprintf(stderr, "[mlaa] filter runs: in 0x%08X out 0x%08X, scene on the GPU 0x%08X, %ux%u pitch %u\n", vm_read32(job + 0x0c),
                    vm_read32(job + 0x10), scene, vm_read16(job + 0x1c), vm_read16(job + 0x1e), vm_read16(job + 0x20));
        }
    }
    mlaa_wait_quiet(vm_read32(obj + 8));
    __real__Z13func_007E89ECP11ppu_context(ctx);
}
#endif

#if (defined(__linux__) || defined(PS3_MINGW))
/* MSA_SPUS=<5|6>: how many SPUs the game's SPURS gets. A PS3 title has six; this one asks for five
 * (0x012EBCC0) and leaves the sixth to MultiStream's own group. Here an SPU is a host thread, so the
 * job lists of a frame can be spread over more of them: six by default (MSA_SPUS=5: as on the console), 45.2 -> 46.7
 * fps standing at the start of "Aces High"; the game's job queues have cells for six, seven hang the boot. The count alone is not enough: each workload
 * carries a priority per SPU, zero meaning "never on this one", and a largest number of SPUs at once. */
static unsigned msa_spus(void)
{
    static const unsigned n = [] { const char* e = getenv("MSA_SPUS"); const int v = e ? atoi(e) : 6; return (unsigned)(v < 5 || v > 6 ? 6 : v); }();
    return n;
}
static void msa_spu_prio(const char* what, uint32_t prio, uint64_t* most, uint32_t lr)
{
    static const bool log = getenv("MSA_SPUS_LOG") != nullptr;
    if (log) fprintf(stderr, "[spus] %s from 0x%08X: priorities %02X%02X%02X%02X %02X%02X%02X%02X, at most %u\n", what, lr, vm_read8(prio), vm_read8(prio + 1),
            vm_read8(prio + 2), vm_read8(prio + 3), vm_read8(prio + 4), vm_read8(prio + 5), vm_read8(prio + 6), vm_read8(prio + 7), (unsigned)*most);
    if (msa_spus() == 5 || vm_read8(prio + 4) == 0 || vm_read8(prio) == 0) return;
    for (unsigned k = 5; k < msa_spus(); ++k) if (!vm_read8(prio + k)) vm_write8(prio + k, vm_read8(prio + k - 5));
    if ((uint32_t)*most == 5) *most = msa_spus();
}
#define MSA_SPU_WRAP(addr) extern "C" void __real__Z13func_##addr##P11ppu_context(ppu_context*); \
    extern "C" void __wrap__Z13func_##addr##P11ppu_context(ppu_context* ctx)
MSA_SPU_WRAP(00F4D3AC)          /* _cellSpursAttributeInitialize(attr, rev, sdk, nSpus, ..) */
{
    fprintf(stderr, "[spus] SPURS for %u SPUs%s\n", (unsigned)ctx->gpr[6], msa_spus() != 5 ? ", changed" : "");
    if (ctx->gpr[6] == 5) ctx->gpr[6] = msa_spus();
    __real__Z13func_00F4D3ACP11ppu_context(ctx);
}
MSA_SPU_WRAP(00F5100C)          /* _cellSpursWorkloadAttributeInitialize(attr, rev, sdk, pm, size, data, priority, min, max on the stack) */
{
    uint64_t most = vm_read64((uint32_t)ctx->gpr[1] + 0x70);
    msa_spu_prio("workload", (uint32_t)ctx->gpr[9], &most, (uint32_t)ctx->lr);
    vm_write64((uint32_t)ctx->gpr[1] + 0x70, most);
    __real__Z13func_00F5100CP11ppu_context(ctx);
}
MSA_SPU_WRAP(00F4D224)          /* _cellSpursTasksetAttributeInitialize(attr, rev, sdk, args, priority, max) */
{
    msa_spu_prio("task set", (uint32_t)ctx->gpr[7], &ctx->gpr[8], (uint32_t)ctx->lr);
    __real__Z13func_00F4D224P11ppu_context(ctx);
}
/* Sharper text: the menus name a font with the size its letters are drawn at (NimbusSanConL-Bla32), in pixels of the console's 720
 * lines, and give the size on screen apart from it. The picture here has more lines, so the letters are drawn that much larger
 * (at most twice: they all have to fit the game's 2048x1024 of letters). MSA_HD_TEXT=<percent>, 100 as on the console. */
MSA_SPU_WRAP(00AA3308)          /* strtol(text, end, base); 0x4D7680: the digits after a font's name */
{
    const uint32_t from = (uint32_t)ctx->lr;
    __real__Z13func_00AA3308P11ppu_context(ctx);
    if (from != 0x004D7680u) return;
    static const int percent = [] { const char* e = getenv("MSA_HD_TEXT"); const int v = e ? atoi(e) : 100; return v < 100 ? 100 : v > 200 ? 200 : v; }();
    const int size = (int32_t)ctx->gpr[3];
    if (size > 0 && size < 200) ctx->gpr[3] = (uint64_t)(int64_t)((size * percent + 50) / 100);
}
MSA_SPU_WRAP(00F50BE4)          /* cellSpursCreateTaskset(spurs, taskset, args, priority, max) */
{
    msa_spu_prio("task set (old call)", (uint32_t)ctx->gpr[6], &ctx->gpr[7], (uint32_t)ctx->lr);
    __real__Z13func_00F50BE4P11ppu_context(ctx);
}
#endif

/* Before the paint and the picture of a customised vehicle reached the title's memory (rsx_draw_engine.c, eng_main_targets_to_guest),
 * the garage saved both empty: the vehicle was black in races and its place in the list bare. Such a file is answered as missing: the
 * title then shows its own picture and builds the paint again from the .ins beside it, and writes a good one over it.
 *   Liveries/<user>/<vehicle>.vsi         256x256 DXT5: every block the same one
 *   Liveries/<user>/Cache/<vehicle>.liv   60 bytes, then 1024x1024 DXT5: all of it zero (what follows is another texture) */
extern "C" int ps3_fs_port_absent(const char* guest, const char* host)
{
    const size_t n = strlen(guest);
    if (n < 4 || !strstr(guest, "/Liveries/")) return 0;
    const int liv = !strcmp(guest + n - 4, ".liv");
    if (!liv && strcmp(guest + n - 4, ".vsi")) return 0;
    FILE* f = fopen(host, "rb");
    if (!f) return 0;
    const size_t want = liv ? 1024u * 1024u : 256u * 256u;
    std::vector<uint8_t> b(want);
    const int all = !fseek(f, liv ? 60 : 0, SEEK_SET) && fread(b.data(), 1, want, f) == want;
    fclose(f);
    if (!all) return 0;
    if (liv) for (size_t i = 0; i < 16; i++) if (b[i]) return 0;
    if (memcmp(b.data(), b.data() + 16, want - 16)) return 0;       /* one block all the way */
    fprintf(stderr, "[fs] '%s' was saved empty: taken as missing\n", guest);
    return 1;
}
