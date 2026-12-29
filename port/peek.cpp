/* PS3_PEEK=<file>: look into the game's memory while it runs (development; off unless set).
 *
 * The file is read ten times a second; a new content is a list of commands, a line each, answers go to stderr
 * as [peek]. Addresses and words are hex, words are the guest's big-endian ones, * matches anything.
 *   find LO HI W W ..   addresses where these words stand in a row (the first 60)
 *   p ADDR O O ..       follow pointers: word at ADDR, then the word at that plus O, and so on
 *   r ADDR N            N words        w ADDR W ..   write words        hold ADDR W   write it 1000 times a second
 *   mem LO HI FILE      that memory, raw, to a file
 *   spu PREFIX          the SPU contexts: a line each, local store to PREFIX<n>.ls, registers to PREFIX<n>.gpr */
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#if defined(__linux__)
#include <sys/uio.h>
#include <unistd.h>
#endif
#ifdef PS3_MINGW
#include <windows.h>
#endif
#include "../repo/runtime/spu/spu_context.h"
extern "C" uint8_t* vm_base;
extern "C" void spu_coh_each(void (*)(const spu_context*, uint32_t, void*), void*);
extern "C" int spu_coh_is_reserved(uint32_t);
extern "C" uint8_t g_vm_page_bitmap[65536 / 8];
/* The bitmap knows only what the SPUs have touched; about the rest ask the kernel. */
static bool there(uint32_t a)
{
    if (g_vm_page_bitmap[a >> 19] >> (a >> 16 & 7) & 1) return true;
#if defined(PS3_MINGW)
    MEMORY_BASIC_INFORMATION m; return VirtualQuery(vm_base + a, &m, sizeof m) && m.State == MEM_COMMIT;
#elif defined(__linux__)
    char c; iovec to = { &c, 1 }, from = { vm_base + a, 1 };
    return process_vm_readv(getpid(), &to, 1, &from, 1, 0) == 1;
#else
    return false;
#endif
}
static uint32_t rd(uint32_t a) { uint32_t v; memcpy(&v, vm_base + a, 4); return __builtin_bswap32(v); }
static void wr(uint32_t a, uint32_t v) { v = __builtin_bswap32(v); __atomic_store_n(reinterpret_cast<uint32_t*>(vm_base + (a & ~3u)), v, __ATOMIC_RELAXED); }
static std::mutex s_mu; static std::map<uint32_t, uint32_t> s_hold;
static void run(const std::string& line)
{
    std::istringstream in(line); std::string op, t; std::vector<uint32_t> v; std::vector<bool> any;
    in >> op;
    if (op == "mem") {
        std::string lo, hi, fn; in >> lo >> hi >> fn; const uint32_t a = strtoul(lo.c_str(), nullptr, 16) & ~0xFFFFu, b = strtoul(hi.c_str(), nullptr, 16);
        if (FILE* f = fopen(fn.c_str(), "wb")) { static const char z[65536] = {}; for (uint64_t x = a; x < b; x += 65536) fwrite(there((uint32_t)x) ? (const char*)vm_base + x : z, 1, 65536, f); fclose(f); fprintf(stderr, "[peek] mem %08X..%08X\n", a, b); }
        return;
    }
    if (op == "spu") {
        struct O { std::string fn; int n; } o{ "", 0 }; in >> o.fn;
        spu_coh_each([](const spu_context* c, uint32_t slot, void* p) {
            O& o = *(O*)p; const uint32_t l = slot & ~127u;
            fprintf(stderr, "[peek] spu %d ctx %p img %d pc %05X reserved %d %08X slot %08X marked %d same %d event %X mask %X lr %05X\n", o.n, (const void*)c, c->image_id, c->pc & 0x3FFFFu, (int)c->resv_valid, (uint32_t)c->resv_ea, slot,
                    slot ? spu_coh_is_reserved(l) : -1, slot ? !memcmp(vm_base + l, c->resv_line, 128) : -1, (unsigned)c->event_status, (unsigned)c->event_mask, c->gpr[0]._u32[0] & 0x3FFFFu);
            if (FILE* f = fopen((o.fn + std::to_string(o.n) + ".ls").c_str(), "wb")) { fwrite(c->ls, 1, 0x40000, f); fclose(f); }
            if (FILE* f = fopen((o.fn + std::to_string(o.n) + ".gpr").c_str(), "wb")) { fwrite(c->gpr, 1, 2048, f); fclose(f); }
            o.n++;
        }, &o);
        return;
    }
    while (in >> t) { any.push_back(t == "*"); v.push_back(any.back() ? 0 : (uint32_t)strtoul(t.c_str(), nullptr, 16)); }
    if (op == "find" && v.size() > 2) {
        int n = 0; const size_t k = v.size() - 2;
        for (uint64_t a = v[0] & ~3u; a + 4 * k <= v[1]; a += 4) {
            if (!(a & 0xFFFF) && !there((uint32_t)a)) { a += 0xFFFC; continue; }
            size_t i = 0; for (; i < k && (any[i + 2] || (there((uint32_t)a + 4 * i) && rd((uint32_t)(a + 4 * i)) == v[i + 2])); i++) {}
            if (i == k && ++n <= 60) fprintf(stderr, "[peek] found %08X\n", (uint32_t)a);
        }
        fprintf(stderr, "[peek] %d places for: %s\n", n, line.c_str());
    } else if (op == "p" && !v.empty()) {
        uint32_t x = there(v[0]) ? rd(v[0]) : 0; fprintf(stderr, "[peek] p %08X: %08X", v[0], x);
        for (size_t i = 1; i < v.size(); i++) { x = there(x + v[i]) ? rd(x + v[i]) : 0; fprintf(stderr, " %08X", x); }
        fprintf(stderr, "\n");
    } else if (op == "r" && v.size() == 2) {
        for (uint32_t i = 0; i < v[1] && there(v[0] + 4 * i); i++) {
            const uint32_t x = rd(v[0] + 4 * i); float f; memcpy(&f, &x, 4);
            fprintf(stderr, "%s%08X(%g)%s", i % 8 ? "" : "[peek] ", x, f, i % 8 == 7 || i + 1 == v[1] ? "\n" : " ");
        }
    } else if (op == "w" && v.size() > 1) {
        for (size_t i = 1; i < v.size(); i++) if (!any[i] && there(v[0] + 4 * (uint32_t)(i - 1))) wr(v[0] + 4 * (uint32_t)(i - 1), v[i]);
        fprintf(stderr, "[peek] wrote %08X\n", v[0]);
    } else if (op == "hold" && v.size() == 2 && there(v[0])) { std::lock_guard<std::mutex> g(s_mu); s_hold[v[0]] = v[1]; fprintf(stderr, "[peek] holding %08X\n", v[0]); }
}
void port_peek_start()
{
    const char* p = getenv("PS3_PEEK"); if (!p || !*p) return;
    std::thread([path = std::string(p)] {
        std::string was;
        for (;; std::this_thread::sleep_for(std::chrono::milliseconds(100))) {
            FILE* f = fopen(path.c_str(), "r"); if (!f) continue;
            char b[8192]; const size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0;
            if (was == b) continue;
            was = b; std::istringstream in(was); std::string l; while (std::getline(in, l)) if (!l.empty()) run(l);
            fflush(stderr);
        }
    }).detach();
    std::thread([] { for (;; std::this_thread::sleep_for(std::chrono::milliseconds(1))) { std::lock_guard<std::mutex> g(s_mu); for (auto& h : s_hold) wr(h.first, h.second); } }).detach();
}
