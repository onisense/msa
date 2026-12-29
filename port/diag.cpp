/*
 * MotorStorm port: hang watchdog.
 *
 * PS3_HANG_DUMP=<seconds>        first dump this long after boot (0/unset = off)
 * PS3_HANG_DUMP_EVERY=<seconds>  repeat interval (default 15)
 *
 * Each dump prints (to stderr):
 *   - which HLE each guest thread is inside right now (g_hle_inflight),
 *   - every guest thread's lr / r3 / sp (ppu_report_guest_lrs),
 *   - for every host thread: where its RIP is, and the lifted guest functions
 *     found as return addresses on its host stack (func_XXXXXXXX+off).
 *
 * Adapted from the watchdog in ps3recomp's runtime/ppu/tests/boot_main.cpp,
 * which the project template does not include.
 */
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#else
#include <csignal>
#include <pthread.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <string>
#include "ppu_recomp.h"

extern "C" const char* g_hle_inflight[];
extern "C" uint32_t    g_last_hle_nid;
extern "C" const char* g_last_hle_name;
extern "C" void        ppu_report_guest_lrs(void);

static const unsigned kInflight = 64;

/* Host pointer -> containing lifted guest function, or 0 when not attributable. */
static uint32_t guest_of(uintptr_t v, uintptr_t* off)
{
    uintptr_t best = 0, next = 0, maxh = 0; uint32_t g = 0;
    for (uint64_t q = 0; q < function_table_count; q++) {
        uintptr_t h = (uintptr_t)function_table[q].func;
        if (h > maxh) maxh = h;
        if (h <= v && h > best) { best = h; g = (uint32_t)function_table[q].addr; }
    }
    for (uint64_t q = 0; q < function_table_count; q++) {
        uintptr_t h = (uintptr_t)function_table[q].func;
        if (h > best && (next == 0 || h < next)) next = h;
    }
    if (!g || best == maxh || v - best > 0x4000u) return 0;
    *off = v - best;
    return g;
}

/* PS3_HOST_WWATCH: the most recent write that left the watched word NON-ZERO (e.g. who took a
 * spinlock and never released it), printed by every hang dump. */
static char s_ww_last[2048];
static std::atomic<long> s_ww_last_n{0};
static thread_local char t_ww_buf[2048];

static void dump_host_threads(void);
#if !defined(_WIN32)
static void hd_install(void);
#endif

static void dump_once(int n)
{
    fprintf(stderr, "[HANG] ===== dump %d; last HLE 0x%08X (%s)\n", n, g_last_hle_nid,
            g_last_hle_name ? g_last_hle_name : "");
    for (unsigned t = 0; t < kInflight; t++)
        if (g_hle_inflight[t]) fprintf(stderr, "[HANG] guest-tid %-3u inside HLE %s\n", t, g_hle_inflight[t]);
    ppu_report_guest_lrs();
    if (long ln = s_ww_last_n.load()) fprintf(stderr, "[HANG] last non-zero write to watched word (hit #%ld):\n%s", ln, s_ww_last);

    /* PS3_HANG_FIND=<hex>[,<hex>...]: scan committed guest memory 0x00010000..0x40000000 for
     * big-endian u32 values in [v, v+0x10) and print where they are (first 40 per value) --
     * "who holds a pointer to this counter". */
    if (const char* fl = getenv("PS3_HANG_FIND")) {
        const char* p = fl;
        while (*p) {
            char* endp = nullptr;
            uint32_t v = (uint32_t)strtoul(p, &endp, 16);
            if (endp == p) break;
            int hits = 0;
#ifdef _WIN32
            for (uint32_t base = 0x00010000u; base < 0x40000000u && hits < 40; ) {
                MEMORY_BASIC_INFORMATION mbi;
                if (!VirtualQuery(vm_base + base, &mbi, sizeof mbi)) break;
                uint32_t rend = (uint32_t)((uint8_t*)mbi.BaseAddress + mbi.RegionSize - vm_base);
                if (rend <= base) break;
                if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                    for (uint32_t a = base & ~3u; a + 4 <= rend && hits < 40; a += 4) {
                        const uint8_t* b = vm_base + a;
                        uint32_t w = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
                        if (w - v < 0x10u) { fprintf(stderr, "[HANG] find 0x%08X: at 0x%08X = 0x%08X\n", v, a, w); hits++; }
                    }
                }
                base = rend;
            }
#else
            /* The POSIX arena is one MAP_NORESERVE mapping. Pages that were never touched are
             * all zero, so only resident ones (mincore) are scanned; that also keeps the scan
             * from faulting in 1 GB of zero pages. */
            {
                unsigned char vec = 0;
                for (uint32_t pg = 0x00010000u; pg < 0x40000000u && hits < 40; pg += 0x1000u) {
                    if (mincore(vm_base + pg, 0x1000, &vec) != 0 || !(vec & 1)) continue; /* not resident: all zero */
                    for (uint32_t a = pg; a < pg + 0x1000u && hits < 40; a += 4) {
                        const uint8_t* b = vm_base + a;
                        uint32_t w = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
                        if (w - v < 0x10u) { fprintf(stderr, "[HANG] find 0x%08X: at 0x%08X = 0x%08X\n", v, a, w); hits++; }
                    }
                }
            }
#endif
            p = (*endp == ',') ? endp + 1 : endp;
            if (!*endp) break;
        }
    }
    /* PS3_HANG_CHAIN=<hex>:<+off>:<+off>...[,...]: follow guest pointers (each step: a = u32[a] + off)
     * and dump 64 bytes at the end -- heap layouts differ from run to run. */
    if (const char* cl = getenv("PS3_HANG_CHAIN")) {
        std::string all(cl); size_t pos = 0;
        while (pos <= all.size()) {
            size_t c = all.find(',', pos); if (c == std::string::npos) c = all.size();
            std::string one = all.substr(pos, c - pos); pos = c + 1;
            if (one.empty()) break;
            uint32_t a = (uint32_t)strtoul(one.c_str(), 0, 16);
            fprintf(stderr, "[HANG] chain %s: %08X", one.c_str(), a);
            size_t q = one.find(':');
            while (q != std::string::npos) {
                uint32_t off = (uint32_t)strtoul(one.c_str() + q + 1, 0, 16);
                const uint8_t* b = vm_base + a;
                a = ((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]) + off;
                fprintf(stderr, " -> %08X", a);
                q = one.find(':', q + 1);
            }
            fprintf(stderr, "\n");
            for (int r = 0; r < 4; r++) {
                fprintf(stderr, "[HANG]   %08X:", a + 16 * r);
                for (int w = 0; w < 4; w++) { const uint8_t* b = vm_base + a + 16 * r + 4 * w;
                    fprintf(stderr, " %02X%02X%02X%02X", b[0], b[1], b[2], b[3]); }
                fprintf(stderr, "\n");
            }
        }
    }
    /* PS3_HANG_MEM=<hex>[,<hex>...]: big-endian guest u32 at each address (+next 3 words). */
    if (const char* mlist = getenv("PS3_HANG_MEM")) {
        const char* p = mlist;
        while (*p) {
            char* endp = nullptr;
            unsigned long a = strtoul(p, &endp, 16);
            if (endp == p) break;
            fprintf(stderr, "[HANG] mem %08lX:", a);
            for (int w = 0; w < 4; w++) {
                const uint8_t* b = vm_base + (uint32_t)(a + 4 * w);
                fprintf(stderr, " %02X%02X%02X%02X", b[0], b[1], b[2], b[3]);
            }
            fprintf(stderr, "\n");
            p = (*endp == ',') ? endp + 1 : endp;
            if (!*endp) break;
        }
    }

    /* PS3_HANG_SAVE=<hexEA>:<hexLen>:<path>[;...]: write raw guest memory to files (first dump only). */
    if (const char* sl = getenv("PS3_HANG_SAVE")) {
        static int saved = 0;
        if (!saved) {
            saved = 1;
            std::string all(sl);
            size_t pos = 0;
            while (pos < all.size()) {
                size_t semi = all.find(';', pos);
                std::string item = all.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
                pos = semi == std::string::npos ? all.size() : semi + 1;
                size_t c1 = item.find(':'), c2 = c1 == std::string::npos ? c1 : item.find(':', c1 + 1);
                if (c2 == std::string::npos) continue;
                uint32_t ea = (uint32_t)strtoul(item.substr(0, c1).c_str(), 0, 16);
                uint32_t len = (uint32_t)strtoul(item.substr(c1 + 1, c2 - c1 - 1).c_str(), 0, 16);
                std::string path = item.substr(c2 + 1);
                if (FILE* f = fopen(path.c_str(), "wb")) {
                    fwrite(vm_base + ea, 1, len, f);
                    fclose(f);
                    fprintf(stderr, "[HANG] saved guest 0x%08X+0x%X -> %s\n", ea, len, path.c_str());
                }
            }
        }
    }

    dump_host_threads();
    fflush(stderr);
}

#ifdef _WIN32
/* Every host thread: where its RIP is and the lifted guest functions on its host stack. */
static void dump_host_threads(void)
{
    HMODULE self = GetModuleHandleA(NULL);
    /* Collect first, print after resume: a suspended thread may hold the CRT lock. */
    static char buf[1 << 16];
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (snap == INVALID_HANDLE_VALUE) return;
    if (Thread32First(snap, &te)) do {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!th) continue;
        size_t len = 0; buf[0] = 0;
        int frames = 0;
        if (SuspendThread(th) != (DWORD)-1) {
            CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(th, &c)) {
                uintptr_t off = 0;
                uint32_t g = guest_of((uintptr_t)c.Rip, &off);
                HMODULE m = NULL;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)c.Rip, &m);
                char mod[MAX_PATH] = "?";
                if (m && m != self) { GetModuleFileNameA(m, mod, sizeof mod); }
                const char* base = strrchr(mod, '\\');
                len += snprintf(buf + len, sizeof buf - len, "[HANG] tid %5lu rip %s",
                                (unsigned long)te.th32ThreadID,
                                m == self ? "EXE" : (base ? base + 1 : mod));
                if (g) len += snprintf(buf + len, sizeof buf - len, " func_%08X+0x%llX", g, (unsigned long long)off);
                len += snprintf(buf + len, sizeof buf - len, "\n");

                uint64_t* sp = (uint64_t*)c.Rsp;
                MEMORY_BASIC_INFORMATION mbi;
                if (VirtualQuery(sp, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
                    !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                    uint64_t end = (uint64_t)mbi.BaseAddress + mbi.RegionSize;
                    long maxk = (long)((end - (uint64_t)sp) / 8);
                    if (maxk > 0x200000 / 8) maxk = 0x200000 / 8;
                    uint32_t last = 0;
                    /* PS3_HANG_RVA=1: also print EXE return addresses that are not lifted PPU
                     * code (SPU lifted functions, runtime) as RVAs -- resolve them with the
                     * linker map (tools/symbolize.py). */
                    static int s_rva = -1; if (s_rva < 0) s_rva = getenv("PS3_HANG_RVA") ? 1 : 0;
                    const uintptr_t ib = (uintptr_t)self;
                    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(ib + ((const IMAGE_DOS_HEADER*)ib)->e_lfanew);
                    const uintptr_t ie = ib + nt->OptionalHeader.SizeOfImage;
                    int rvas = 0;
                    for (long k = 0; k < maxk && frames < 24 && len < sizeof buf - 128; k++) {
                        uintptr_t o2 = 0;
                        uint32_t gg = guest_of((uintptr_t)sp[k], &o2);
                        if (gg && gg != last) {
                            len += snprintf(buf + len, sizeof buf - len, "[HANG]        <- func_%08X+0x%llX\n",
                                            gg, (unsigned long long)o2);
                            last = gg; frames++;
                        } else if (!gg && s_rva && rvas < 20 && (uintptr_t)sp[k] > ib + 0x1000 && (uintptr_t)sp[k] < ie) {
                            len += snprintf(buf + len, sizeof buf - len, "[HANG]        <- rva 0x%llX\n",
                                            (unsigned long long)((uintptr_t)sp[k] - ib));
                            rvas++; frames++;
                        }
                    }
                }
            }
            ResumeThread(th);
        }
        CloseHandle(th);
        /* skip host-only threads parked in a DLL with no guest frames: they are noise */
        if (frames || strstr(buf, "func_")) fputs(buf, stderr);
    } while (Thread32Next(snap, &te));
    CloseHandle(snap);
}
#else
/* Linux: defined below, next to the sampling profiler (signal-parks each thread). */
#endif

static void hang_loop(void)
{
    const char* e = getenv("PS3_HANG_DUMP");
    unsigned first = e ? (unsigned)atoi(e) : 0;
    const char* r = getenv("PS3_HANG_DUMP_EVERY");
    unsigned every = r ? (unsigned)atoi(r) : 15;
    if (!every) every = 15;
    /* PS3_HANG_DUMP_GO=<file>: a dump whenever that file appears (it is taken away), whatever the time. */
    if (const char* go = getenv("PS3_HANG_DUMP_GO")) {
        for (int n = 1;; std::this_thread::sleep_for(std::chrono::milliseconds(200)))
            if (FILE* f = fopen(go, "r")) { fclose(f); remove(go); dump_once(n++); }
    }
    std::this_thread::sleep_for(std::chrono::seconds(first));
    for (int n = 1;; n++) { dump_once(n); std::this_thread::sleep_for(std::chrono::seconds(every)); }
}

/* ---------------------------------------------------------------------------
 * PS3_HOST_WWATCH=<hex guest EA>: catch EVERY write to that guest word, including
 * writes made by host code (HLE handlers, loader, memcpy) that PPU_WWATCH cannot
 * see. The 4 KB host page is made read-only; the first-chance AV handler logs
 * writes that hit [ea, ea+4), re-opens the page, single-steps the faulting
 * instruction, and re-protects it. Diagnostic only: slow on a hot page, and a
 * write racing on another thread during the single step can slip through.
 * -------------------------------------------------------------------------*/
static uintptr_t s_ww_host = 0, s_ww_page = 0;
static uint32_t  s_ww_ea = 0;
static std::atomic<long> s_ww_hits{0};
static thread_local int s_ww_stepping = 0;
static void wwatch_arm_now(void);

#ifdef _WIN32


static LONG WINAPI ww_veh(EXCEPTION_POINTERS* ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION && s_ww_page) {
        ULONG_PTR kind = ep->ExceptionRecord->ExceptionInformation[0];  /* 1 = write */
        uintptr_t a = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
        if (kind == 1 && (a & ~(uintptr_t)0xFFF) == s_ww_page) {
            if (a + 8 > s_ww_host && a < s_ww_host + 4) {
                long n = ++s_ww_hits;
                {   int k2 = 0; uintptr_t o1 = 0;
                    uint32_t g1 = guest_of((uintptr_t)ep->ContextRecord->Rip, &o1);
                    k2 += snprintf(t_ww_buf + k2, sizeof t_ww_buf - k2, "[HANG]   host tid %lu hit #%ld at func_%08X+0x%llX\n",
                                   GetCurrentThreadId(), n, g1, (unsigned long long)o1);
                    uint64_t* sp1 = (uint64_t*)ep->ContextRecord->Rsp; uint32_t last1 = 0; int fr1 = 0;
                    for (int k = 0; k < 4096 && fr1 < 14 && k2 < (int)sizeof t_ww_buf - 64; k++) {
                        uintptr_t o2 = 0; uint32_t gg = guest_of((uintptr_t)sp1[k], &o2);
                        if (gg && gg != last1) { k2 += snprintf(t_ww_buf + k2, sizeof t_ww_buf - k2, "[HANG]     <- func_%08X+0x%llX\n", gg, (unsigned long long)o2); last1 = gg; fr1++; }
                    }
                    t_ww_buf[sizeof t_ww_buf - 1] = 0; }
                if (n <= 64) {
                    uintptr_t off = 0;
                    HMODULE self = GetModuleHandleA(NULL);
                    uint32_t g = guest_of((uintptr_t)ep->ContextRecord->Rip, &off);
                    const uint8_t* b = (const uint8_t*)s_ww_host;
                    fprintf(stderr, "[hww] #%ld write to 0x%08X (old %02X%02X%02X%02X) host rip rva=0x%llX%s",
                            n, s_ww_ea, b[0], b[1], b[2], b[3],
                            (unsigned long long)(ep->ContextRecord->Rip - (DWORD64)self),
                            g ? "" : "\n");
                    if (g) fprintf(stderr, " func_%08X+0x%llX\n", g, (unsigned long long)off);
                    uint64_t* sp = (uint64_t*)ep->ContextRecord->Rsp;
                    uint32_t last = 0; int fr = 0;
                    for (int k = 0; k < 4096 && fr < 10; k++) {
                        uintptr_t o2 = 0; uint32_t gg = guest_of((uintptr_t)sp[k], &o2);
                        if (gg && gg != last) { fprintf(stderr, "[hww]     <- func_%08X+0x%llX\n", gg, (unsigned long long)o2); last = gg; fr++; }
                    }
                    fflush(stderr);
                }
            }
            DWORD old;
            VirtualProtect((void*)s_ww_page, 0x1000, PAGE_READWRITE, &old);
            ep->ContextRecord->EFlags |= 0x100;   /* trap after this one instruction */
            s_ww_stepping = 1;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code == EXCEPTION_SINGLE_STEP && s_ww_stepping) {
        s_ww_stepping = 0;
        const uint8_t* b = (const uint8_t*)s_ww_host;
        if (b[0] | b[1] | b[2] | b[3]) { memcpy(s_ww_last, t_ww_buf, sizeof s_ww_last); s_ww_last_n = s_ww_hits.load(); }
        if (s_ww_hits <= 64)
            fprintf(stderr, "[hww]     new %02X%02X%02X%02X\n", b[0], b[1], b[2], b[3]);
        DWORD old;
        VirtualProtect((void*)s_ww_page, 0x1000, PAGE_READONLY, &old);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* Called after the ELF is loaded (the page is committed and holds its initial bytes). */
static DWORD WINAPI wwatch_delay_thread(LPVOID p) { Sleep((DWORD)(uintptr_t)p); wwatch_arm_now(); return 0; }
/* PS3_HOST_WWATCH_DELAY=<s>: arm later -- a heap page that sys_memory maps after boot loses an
 * early PAGE_READONLY when it is (re)committed. */
extern "C" void port_host_wwatch_arm(void)
{
    const char* e = getenv("PS3_HOST_WWATCH");
    if (!e || !*e) return;
    if (const char* d = getenv("PS3_HOST_WWATCH_DELAY")) {
        CreateThread(NULL, 0, wwatch_delay_thread, (LPVOID)(uintptr_t)(atoi(d) * 1000u), 0, NULL);
        return;
    }
    wwatch_arm_now();
}
static void wwatch_arm_now(void)
{
    const char* e = getenv("PS3_HOST_WWATCH");
    s_ww_ea = (uint32_t)strtoul(e, 0, 16);
    s_ww_host = (uintptr_t)(vm_base + s_ww_ea);
    s_ww_page = s_ww_host & ~(uintptr_t)0xFFF;
    volatile uint8_t touch = *(volatile uint8_t*)s_ww_host; (void)touch;   /* commit it */
    AddVectoredExceptionHandler(1, ww_veh);
    DWORD old;
    BOOL ok = VirtualProtect((void*)s_ww_page, 0x1000, PAGE_READONLY, &old);
    const uint8_t* b = (const uint8_t*)s_ww_host;
    fprintf(stderr, "[hww] armed on guest 0x%08X (initial %02X%02X%02X%02X) protect=%s\n",
            s_ww_ea, b[0], b[1], b[2], b[3], ok ? "ok" : "FAILED");
}

#else /* POSIX: the same scheme over mprotect + SIGSEGV, and the x86 trap flag + SIGTRAP. */
static struct sigaction s_ww_prev_segv, s_ww_prev_trap;

/* Async-signal context: snprintf into the thread's buffer and write(2) it, no stdio locks. */
static void ww_write(const char* p, int n) { if (n > 0) { ssize_t r = write(2, p, (size_t)n); (void)r; } }

/* PS3_HOST_WWATCH_PAGE=<n>: every write to the address's 4 KB page, the first n of them, a line each:
 * time, address, new word and the guest functions on the stack, the nearest first. */
static const long s_ww_all = getenv("PS3_HOST_WWATCH_PAGE") ? atol(getenv("PS3_HOST_WWATCH_PAGE")) : 0;
static thread_local uintptr_t t_ww_at;
static void ww_segv(int sig, siginfo_t* si, void* uc_)
{
    ucontext_t* uc = (ucontext_t*)uc_;
    uintptr_t a = (uintptr_t)si->si_addr;
    if (s_ww_page && (a & ~(uintptr_t)0xFFF) == s_ww_page) {
        t_ww_at = a;
        if (s_ww_all) {
            int k2 = 0, fr = 0; uint32_t last = 0; uintptr_t o = 0;
            uint64_t* sp = (uint64_t*)uc->uc_mcontext.gregs[REG_RSP];
            k2 += snprintf(t_ww_buf, sizeof t_ww_buf, " %X", last = guest_of((uintptr_t)uc->uc_mcontext.gregs[REG_RIP], &o));
            for (int k = 0; k < 6000 && fr < 16 && k2 < (int)sizeof t_ww_buf - 32; k++) {
                uint32_t g = guest_of((uintptr_t)sp[k], &o);
                if (g && g != last) { k2 += snprintf(t_ww_buf + k2, sizeof t_ww_buf - k2, " %X", last = g); fr++; }
            }
        } else if (a + 8 > s_ww_host && a < s_ww_host + 4) {
            long n = ++s_ww_hits;
            uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
            uint64_t* sp = (uint64_t*)uc->uc_mcontext.gregs[REG_RSP];
            int k2 = 0; uintptr_t o1 = 0;
            uint32_t g1 = guest_of(rip, &o1);
            k2 += snprintf(t_ww_buf + k2, sizeof t_ww_buf - k2, "[HANG]   host tid %ld hit #%ld at func_%08X+0x%llX\n",
                           (long)syscall(SYS_gettid), n, g1, (unsigned long long)o1);
            uint32_t last1 = 0; int fr1 = 0;
            for (int k = 0; k < 4096 && fr1 < 14 && k2 < (int)sizeof t_ww_buf - 64; k++) {
                uintptr_t o2 = 0; uint32_t gg = guest_of((uintptr_t)sp[k], &o2);
                if (gg && gg != last1) { k2 += snprintf(t_ww_buf + k2, sizeof t_ww_buf - k2, "[HANG]     <- func_%08X+0x%llX\n", gg, (unsigned long long)o2); last1 = gg; fr1++; }
            }
            t_ww_buf[sizeof t_ww_buf - 1] = 0;
            if (n <= 64) {
                const uint8_t* b = (const uint8_t*)s_ww_host;
                char line[256];
                ww_write(line, snprintf(line, sizeof line, "[hww] #%ld write to 0x%08X (old %02X%02X%02X%02X) host rip %p\n",
                                        n, s_ww_ea, b[0], b[1], b[2], b[3], (void*)rip));
                ww_write(t_ww_buf, (int)strlen(t_ww_buf));
            }
        }
        mprotect((void*)s_ww_page, 0x1000, PROT_READ | PROT_WRITE);
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100;   /* trap after this one instruction */
        s_ww_stepping = 1;
        return;
    }
    /* Not ours: hand it to whoever was installed before (the runtime's fault reporter). */
    if (s_ww_prev_segv.sa_flags & SA_SIGINFO) { if (s_ww_prev_segv.sa_sigaction) { s_ww_prev_segv.sa_sigaction(sig, si, uc_); return; } }
    else if (s_ww_prev_segv.sa_handler != SIG_DFL && s_ww_prev_segv.sa_handler != SIG_IGN) { s_ww_prev_segv.sa_handler(sig); return; }
    signal(SIGSEGV, SIG_DFL);
    raise(SIGSEGV);
}

static void ww_trap(int sig, siginfo_t* si, void* uc_)
{
    if (s_ww_stepping) {
        ucontext_t* uc = (ucontext_t*)uc_;
        s_ww_stepping = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
        if (s_ww_all) {
            const uint8_t* q = (const uint8_t*)(t_ww_at & ~(uintptr_t)3); struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            static char l[4096]; const long n = ++s_ww_hits;
            if (n <= s_ww_all) {
                ww_write(l, snprintf(l, sizeof l, "[hwp] %ld.%06ld %X %02X%02X%02X%02X%02X%02X%02X%02X%s\n", (long)ts.tv_sec, ts.tv_nsec / 1000,
                                     (unsigned)(t_ww_at - (uintptr_t)vm_base), q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], t_ww_buf));
                mprotect((void*)s_ww_page, 0x1000, PROT_READ);
            }
            return;
        }
        const uint8_t* b = (const uint8_t*)s_ww_host;
        if (b[0] | b[1] | b[2] | b[3]) { memcpy(s_ww_last, t_ww_buf, sizeof s_ww_last); s_ww_last_n = s_ww_hits.load(); }
        if (s_ww_hits <= 64) {
            char line[64];
            ww_write(line, snprintf(line, sizeof line, "[hww]     new %02X%02X%02X%02X\n", b[0], b[1], b[2], b[3]));
        }
        mprotect((void*)s_ww_page, 0x1000, PROT_READ);
        return;
    }
    if (s_ww_prev_trap.sa_flags & SA_SIGINFO) { if (s_ww_prev_trap.sa_sigaction) s_ww_prev_trap.sa_sigaction(sig, si, uc_); }
    else if (s_ww_prev_trap.sa_handler != SIG_DFL && s_ww_prev_trap.sa_handler != SIG_IGN) s_ww_prev_trap.sa_handler(sig);
}

/* PS3_HOST_WWATCH_DELAY=<s>: arm later (see the Windows version). */
extern "C" void port_host_wwatch_arm(void)
{
    const char* e = getenv("PS3_HOST_WWATCH");
    if (!e || !*e) return;
    if (const char* d = getenv("PS3_HOST_WWATCH_DELAY")) {
        unsigned secs = (unsigned)atoi(d);
        std::thread([secs] { std::this_thread::sleep_for(std::chrono::seconds(secs)); wwatch_arm_now(); }).detach();
        return;
    }
    wwatch_arm_now();
}
static void wwatch_arm_now(void);
static uint32_t s_ww_req;
/* Arm on an address found at run time (sys_timer_usleep's PS3_WAIT_OBJ_ARM). */
extern "C" void port_host_wwatch_arm_ea(uint32_t ea) { s_ww_req = ea; wwatch_arm_now(); }
static void wwatch_arm_now(void)
{
    const char* e = getenv("PS3_HOST_WWATCH");
    s_ww_ea = s_ww_req ? s_ww_req : (uint32_t)strtoul(e + (*e == '*'), 0, 16);
    if (!s_ww_req && *e == '*') {   /* "*<address>": what the pointer there says now */
        uint32_t v; memcpy(&v, vm_base + s_ww_ea, 4); s_ww_ea = __builtin_bswap32(v) & ~3u;
    }
    s_ww_host = (uintptr_t)(vm_base + s_ww_ea);
    s_ww_page = s_ww_host & ~(uintptr_t)0xFFF;
    volatile uint8_t touch = *(volatile uint8_t*)s_ww_host; (void)touch;   /* fault it in */
    struct sigaction sa = {};
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = ww_segv; sigaction(SIGSEGV, &sa, &s_ww_prev_segv);
    sa.sa_sigaction = ww_trap; sigaction(SIGTRAP, &sa, &s_ww_prev_trap);
    int ok = mprotect((void*)s_ww_page, 0x1000, PROT_READ) == 0;
    const uint8_t* b = (const uint8_t*)s_ww_host;
    fprintf(stderr, "[hww] armed on guest 0x%08X (initial %02X%02X%02X%02X) protect=%s\n",
            s_ww_ea, b[0], b[1], b[2], b[3], ok ? "ok" : "FAILED");
}
#endif

extern "C" void port_hang_watchdog_start(void)
{
    const char* e = getenv("PS3_HANG_DUMP");
    if (e && atoi(e) > 0) {
#if !defined(_WIN32)
        hd_install();
#endif
        std::thread(hang_loop).detach();
    }
}

#if !defined(_WIN32)
/* ---------------------------------------------------------------------------
 * PS3_PROF=<ms>: in-process sampling profiler for Linux (no perf, no ptrace needed).
 *
 * Every <ms> milliseconds a helper thread signals every thread of the process
 * (tgkill, a real-time signal); the handler stores that thread's RIP in a ring.
 * Every PS3_PROF_EVERY seconds (default 10) the samples are attributed to
 * symbols of the executable (its own nm table, read once) or to the shared
 * object they fall in (/proc/self/maps), and the top entries are printed per
 * thread name and overall as "[prof] ...". Threads named by the runtime keep
 * their names (/proc/self/task/<tid>/comm).
 * -------------------------------------------------------------------------*/
#include <dirent.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <algorithm>
#include <map>
#include <vector>

namespace {
struct ProfSample { uint64_t rip; int tid; uint64_t ret[40]; uint64_t bt[62]; };
/* PS3_PROF_RAW=<thread name, main = the first>:<file>: only that thread, its whole chain of the executable's functions, one line a sample (time in ms first). */
std::string s_prof_raw_name; FILE* s_prof_raw;
/* PS3_PROF_WAIT=1: sample blocked threads too, with a short host backtrace, and
 * report per thread the top call chains (executable symbols only) -- where
 * each thread spends wall time, waits included. */
int s_prof_wait;
/* PS3_PROF_SYM=<a,b,..>: also histogram the sample addresses inside these
 * symbols (exe-relative, for addr2line -e <exe> -i). */
std::vector<std::string> s_prof_syms;
std::map<uint64_t, unsigned> s_prof_pc;
const unsigned kProfRing = 1u << 16;
ProfSample* s_prof_ring;
std::atomic<unsigned> s_prof_head{0};

int s_prof_sig;
size_t s_prof_top = 8;

void prof_handler(int, siginfo_t*, void* uc_)
{
    const ucontext_t* uc = (const ucontext_t*)uc_;
    const unsigned i = s_prof_head.fetch_add(1, std::memory_order_relaxed) & (kProfRing - 1);
    s_prof_ring[i].rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    s_prof_ring[i].tid = (int)syscall(SYS_gettid);
    /* the top words of the stack: a library leaf's return address is among them */
    memcpy(s_prof_ring[i].ret, (const void*)uc->uc_mcontext.gregs[REG_RSP], sizeof s_prof_ring[i].ret);
    if (s_prof_wait) {
        void* f[64]; const int most = s_prof_raw ? 64 : 24; int n = backtrace(f, most);
        for (int k = 0; k < 62; k++) s_prof_ring[i].bt[k] = k + 2 < n ? (uint64_t)f[k + 2] : 0;
    }
}

struct Sym { uint64_t addr; std::string name; };
std::vector<Sym> s_syms;
uint64_t s_exe_base, s_exe_lo, s_exe_hi;
struct Map { uint64_t lo, hi; std::string name; };
std::vector<Map> s_maps;

void prof_load_maps(void)
{
    s_maps.clear();
    char exe[1024] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) exe[n] = 0;
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[2048];
    s_exe_lo = ~0ull; s_exe_hi = 0; s_exe_base = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long lo, hi, off; char perm[8]; char path[1500] = "";
        if (sscanf(line, "%llx-%llx %7s %llx %*s %*s %1499[^\n]", &lo, &hi, perm, &off, path) < 4) continue;
        const char* p = path; while (*p == ' ') p++;
        if (!strcmp(p, exe)) {
            if (off == 0 && !s_exe_base) s_exe_base = lo;
            if (perm[2] == 'x') { if (lo < s_exe_lo) s_exe_lo = lo; if (hi > s_exe_hi) s_exe_hi = hi; }
        } else if (perm[2] == 'x') {
            const char* b = strrchr(p, '/');
            s_maps.push_back({lo, hi, *p ? (b ? b + 1 : p) : "[anon]"});
        }
    }
    fclose(f);
}

void prof_load_syms(void)
{
    char exe[1024] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return;
    exe[n] = 0;
    std::string cmd = std::string("nm -n --defined-only '") + exe + "' 2>/dev/null";
    FILE* f = popen(cmd.c_str(), "r");   /* not /proc/self/exe: in the child that is nm */
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        unsigned long long a; char t; char name[1800];
        if (sscanf(line, "%llx %c %1799s", &a, &t, name) == 3 && (t == 'T' || t == 't'))
            s_syms.push_back({a, name});
    }
    pclose(f);
}

std::string prof_name(uint64_t rip)
{
    if (rip >= s_exe_lo && rip < s_exe_hi) {
        const uint64_t a = rip - s_exe_base;
        auto it = std::upper_bound(s_syms.begin(), s_syms.end(), a,
                                   [](uint64_t v, const Sym& s) { return v < s.addr; });
        if (it != s_syms.begin()) return (it - 1)->name;
        return "exe?";
    }
    Dl_info di;
    if (dladdr((void*)rip, &di) && di.dli_sname) {
        const char* b = di.dli_fname ? strrchr(di.dli_fname, '/') : nullptr;
        return std::string(di.dli_sname) + "@" + (b ? b + 1 : "?");
    }
    for (const Map& m : s_maps) if (rip >= m.lo && rip < m.hi) return m.name;
    return "?";
}

std::string prof_comm(int tid)
{
    char p[64]; snprintf(p, sizeof p, "/proc/self/task/%d/comm", tid);
    FILE* f = fopen(p, "r"); char b[64] = "?";
    if (f) { if (fgets(b, sizeof b, f)) b[strcspn(b, "\n")] = 0; fclose(f); }
    char out[96]; snprintf(out, sizeof out, "%d:%s", tid, b);
    return out;
}

void prof_loop(unsigned ms, unsigned every)
{
    prof_load_syms();
    const int self = (int)syscall(SYS_gettid);
    unsigned tail = 0;
    auto last = std::chrono::steady_clock::now();
    std::map<int, std::map<std::string, unsigned>> per;   /* tid -> sym -> n */
    std::map<int, unsigned> tid_total;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        if (DIR* d = opendir("/proc/self/task")) {
            while (dirent* e = readdir(d)) {
                const int tid = atoi(e->d_name);
                if (tid <= 0 || tid == self) continue;
                if (s_prof_raw) { static std::map<int, bool> is; auto it = is.find(tid); if (it == is.end()) it = is.emplace(tid, s_prof_raw_name == "main" ? tid == getpid() : prof_comm(tid) == std::to_string(tid) + ":" + s_prof_raw_name).first; if (!it->second) continue; }
                /* only threads that are running: a blocked one would just show its syscall */
                char sp[64]; snprintf(sp, sizeof sp, "/proc/self/task/%d/stat", tid);
                char st[512] = ""; int fd = open(sp, O_RDONLY);
                if (fd < 0) continue;
                ssize_t r = read(fd, st, sizeof st - 1); close(fd);
                if (r <= 0) continue;
                st[r] = 0;
                const char* rp = strrchr(st, ')');
                if (!s_prof_wait && (!rp || rp[1] != ' ' || rp[2] != 'R')) continue;
                syscall(SYS_tgkill, getpid(), tid, s_prof_sig);
            }
            closedir(d);
        }
        /* drain the ring into the tables */
        const unsigned head = s_prof_head.load(std::memory_order_acquire);
        if (head - tail > kProfRing) tail = head - kProfRing;
        if (s_maps.empty()) prof_load_maps();
        for (; tail != head; tail++) {
            const ProfSample& s = s_prof_ring[tail & (kProfRing - 1)];
            if (!s_prof_syms.empty()) {
                const std::string nm = prof_name(s.rip);
                for (auto& w : s_prof_syms) if (nm == w) { s_prof_pc[s.rip - s_exe_base]++; break; }
            }
            if (s_prof_wait) {
                /* chain: leaf name, then the executable's own frames */
                std::string c = prof_name(s.rip);
                int k2 = 0;
                for (int k = 0; k < 62 && s.bt[k] && k2 < (s_prof_raw ? 62 : 9); k++) {
                    if (s.bt[k] < s_exe_lo || s.bt[k] >= s_exe_hi) continue;
                    c += " < " + prof_name(s.bt[k]); k2++;
                }
                if (s_prof_raw && k2 < 4) {      /* the unwinder gave up in lifted code: the code addresses near the top of the stack instead */
                    std::string was; c += " <~";
                    for (uint64_t r : s.ret) if (r >= s_exe_lo && r < s_exe_hi) { const std::string n = prof_name(r); if (n != was && n != "?") c += " " + n; was = n; }
                }
                if (s_prof_raw) fprintf(s_prof_raw, "%.1f %s\n", (double)std::chrono::steady_clock::now().time_since_epoch().count() / 1e6, c.c_str());
                per[s.tid][c]++;
            } else {
                std::string c = prof_name(s.rip);
                if (s.rip < s_exe_lo || s.rip >= s_exe_hi)
                    for (uint64_t r : s.ret)
                        if (r >= s_exe_lo && r < s_exe_hi) { c += " < " + prof_name(r); break; }
                per[s.tid][c]++;
            }
            tid_total[s.tid]++;
        }
        if (std::chrono::steady_clock::now() - last < std::chrono::seconds(every)) continue;
        last = std::chrono::steady_clock::now();
        prof_load_maps();   /* libraries loaded since */
        std::vector<std::pair<unsigned, int>> tids;
        for (auto& kv : tid_total) tids.push_back({kv.second, kv.first});
        std::sort(tids.rbegin(), tids.rend());
        fprintf(stderr, "[prof] ===== running-thread samples, %u ms interval, %zu threads\n", ms, tids.size());
        int shown = 0;
        for (auto& t : tids) {
            if (shown++ >= (s_prof_wait ? 80 : 12)) break;
            auto& m = per[t.second];
            std::vector<std::pair<unsigned, std::string>> v;
            for (auto& kv : m) v.push_back({kv.second, kv.first});
            std::sort(v.rbegin(), v.rend());
            fprintf(stderr, "[prof] thread %s: %u samples\n", prof_comm(t.second).c_str(), t.first);
            for (size_t i = 0; i < v.size() && i < s_prof_top; i++)
                fprintf(stderr, "[prof]   %5.1f%%  %s\n", 100.0 * v[i].first / t.first, v[i].second.c_str());
        }
        if (!s_prof_pc.empty()) {
            std::vector<std::pair<unsigned, uint64_t>> v;
            for (auto& kv : s_prof_pc) v.push_back({kv.second, kv.first});
            std::sort(v.rbegin(), v.rend());
            for (size_t i = 0; i < v.size() && i < 4000; i++)
                fprintf(stderr, "[prof-pc] 0x%llx %u\n", (unsigned long long)v[i].second, v[i].first);
            s_prof_pc.clear();
        }
        fflush(stderr);
        per.clear(); tid_total.clear();
    }
}

/* ---------------------------------------------------------------------------
 * Linux host-thread dump for PS3_HANG_DUMP: every thread is parked in turn by a
 * real-time signal (its handler publishes RIP/RSP and waits), its stack is read
 * from this thread and scanned for return addresses inside lifted guest
 * functions; then it is released. Prints the same "[HANG] tid .. rip .." /
 * "<- func_XXXXXXXX+off" lines as the Windows dump.
 * -------------------------------------------------------------------------*/
std::atomic<int> s_hd_state{0};          /* 0 idle, 1 parked, 2 release */
volatile uint64_t s_hd_rip, s_hd_rsp;
int s_hd_sig;

void hd_handler(int, siginfo_t*, void* uc_)
{
    const ucontext_t* uc = (const ucontext_t*)uc_;
    s_hd_rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    s_hd_rsp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    s_hd_state.store(1, std::memory_order_release);
    struct timespec ts = {0, 100000};
    for (int i = 0; i < 30000 && s_hd_state.load(std::memory_order_acquire) != 2; i++) nanosleep(&ts, nullptr);
    s_hd_state.store(0, std::memory_order_release);
}

struct GFn { uintptr_t h; uint32_t g; };
std::vector<GFn> s_gfn;

uint32_t hd_guest_of(uintptr_t v, uintptr_t* off)
{
    if (s_gfn.empty()) {
        for (uint64_t q = 0; q < function_table_count; q++)
            s_gfn.push_back({(uintptr_t)function_table[q].func, (uint32_t)function_table[q].addr});
        std::sort(s_gfn.begin(), s_gfn.end(), [](const GFn& a, const GFn& b) { return a.h < b.h; });
    }
    auto it = std::upper_bound(s_gfn.begin(), s_gfn.end(), v, [](uintptr_t x, const GFn& f) { return x < f.h; });
    if (it == s_gfn.begin() || it == s_gfn.end()) return 0;
    --it;
    if (v - it->h > 0x4000u) return 0;
    *off = v - it->h;
    return it->g;
}
} // namespace

static void dump_host_threads(void)
{
    if (!s_hd_sig) return;
    if (s_syms.empty()) prof_load_syms();
    prof_load_maps();
    /* all mappings (for stack bounds) */
    std::vector<std::pair<uint64_t, uint64_t>> rw;
    if (FILE* f = fopen("/proc/self/maps", "r")) {
        char line[2048];
        while (fgets(line, sizeof line, f)) {
            unsigned long long lo, hi; char perm[8];
            if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perm) == 3 && perm[0] == 'r') rw.push_back({lo, hi});
        }
        fclose(f);
    }
    const int self = (int)syscall(SYS_gettid);
    std::vector<int> tids;
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) { int t = atoi(e->d_name); if (t > 0 && t != self) tids.push_back(t); }
        closedir(d);
    }
    std::sort(tids.begin(), tids.end());
    for (int tid : tids) {
        s_hd_state.store(0);
        if (syscall(SYS_tgkill, getpid(), tid, s_hd_sig) != 0) continue;
        bool parked = false;
        for (int i = 0; i < 5000; i++) {
            if (s_hd_state.load(std::memory_order_acquire) == 1) { parked = true; break; }
            struct timespec ts = {0, 100000}; nanosleep(&ts, nullptr);
        }
        std::string out;
        char b[256];
        if (!parked) {
            s_hd_state.store(2);
            snprintf(b, sizeof b, "[HANG] tid %s: did not park\n", prof_comm(tid).c_str());
            fputs(b, stderr);
            continue;
        }
        const uint64_t rip = s_hd_rip, rsp = s_hd_rsp;
        uintptr_t off = 0;
        uint32_t g = hd_guest_of((uintptr_t)rip, &off);
        snprintf(b, sizeof b, "[HANG] tid %s rip %s", prof_comm(tid).c_str(), prof_name(rip).c_str());
        out += b;
        if (g) { snprintf(b, sizeof b, " func_%08X+0x%llX", g, (unsigned long long)off); out += b; }
        out += "\n";
        uint64_t end = 0;
        for (auto& m : rw) if (rsp >= m.first && rsp < m.second) { end = m.second; break; }
        if (end > rsp + 0x200000) end = rsp + 0x200000;
        int frames = 0; uint32_t last = 0;
        static uintptr_t stk[0x200000 / 8];
        size_t nw = 0;
        if (end > rsp) {
            struct iovec li = {stk, (size_t)(end - (rsp & ~7ull))}, ri = {(void*)(rsp & ~7ull), li.iov_len};
            ssize_t got = process_vm_readv(getpid(), &li, 1, &ri, 1, 0);
            nw = got > 0 ? (size_t)got / 8 : 0;
        }
        for (size_t k = 0; k < nw && frames < 24; k++) {
            uintptr_t o2 = 0;
            uint32_t gg = hd_guest_of(stk[k], &o2);
            if (gg && gg != last) {
                snprintf(b, sizeof b, "[HANG]        <- func_%08X+0x%llX\n", gg, (unsigned long long)o2);
                out += b; last = gg; frames++;
            }
        }
        s_hd_state.store(2, std::memory_order_release);
        for (int i = 0; i < 5000 && s_hd_state.load() != 0; i++) { struct timespec ts = {0, 100000}; nanosleep(&ts, nullptr); }
        if (frames || g) fputs(out.c_str(), stderr);
    }
}

static void hd_install(void)
{
    s_hd_sig = SIGRTMIN + 8;
    struct sigaction sa = {};
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = hd_handler;
    sigaction(s_hd_sig, &sa, nullptr);
}

/* PORT_PGO=gen builds only: see port/CMakeLists.txt. */
extern "C" __attribute__((weak)) int __llvm_profile_write_file(void);
static void pgo_writer_start(void)
{
    const char* e = getenv("MSA_PGO_WRITE");
    if (e && *e == '/' && __llvm_profile_write_file) {          /* a file: whenever it turns up */
        std::thread([p = std::string(e)] {
            for (;;) { std::this_thread::sleep_for(std::chrono::milliseconds(300));
                       if (!access(p.c_str(), F_OK)) { unlink(p.c_str()); fprintf(stderr, "[pgo] profile written: %d\n", __llvm_profile_write_file()); } }
        }).detach();
        return;
    }
    if (!e || atoi(e) <= 0 || !__llvm_profile_write_file) return;
    std::thread([s = atoi(e)] {
        std::this_thread::sleep_for(std::chrono::seconds(s));
        fprintf(stderr, "[pgo] profile written: %d\n", __llvm_profile_write_file());
    }).detach();
}

extern "C" void port_profiler_start(void)
{
    pgo_writer_start();
    const char* e = getenv("PS3_PROF");
    if (!e || atoi(e) <= 0) return;
    const unsigned ms = (unsigned)atoi(e);
    const char* ev = getenv("PS3_PROF_EVERY");
    const unsigned every = ev && atoi(ev) > 0 ? (unsigned)atoi(ev) : 10;
    s_prof_ring = (ProfSample*)calloc(kProfRing, sizeof(ProfSample));
    if (const char* w = getenv("PS3_PROF_WAIT")) s_prof_wait = atoi(w) > 0;
    if (const char* rw = getenv("PS3_PROF_RAW")) if (const char* c = strchr(rw, ':')) { s_prof_raw_name.assign(rw, c - rw); s_prof_raw = fopen(c + 1, "w"); s_prof_wait = 1; }
    if (const char* ps = getenv("PS3_PROF_SYM")) {
        std::string all = ps; size_t p0 = 0;
        while (p0 <= all.size()) { size_t c = all.find(',', p0); if (c == std::string::npos) c = all.size();
                                   if (c > p0) s_prof_syms.push_back(all.substr(p0, c - p0)); p0 = c + 1; }
    }
    if (s_prof_wait) { void* f[4]; backtrace(f, 4); }   /* load the unwinder outside the handler */
    s_prof_sig = SIGRTMIN + 7;
    if (const char* t = getenv("PS3_PROF_TOP")) if (atoi(t) > 0) s_prof_top = (size_t)atoi(t);
    struct sigaction sa = {};
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = prof_handler;
    sigaction(s_prof_sig, &sa, nullptr);
    /* Optional wall-time delay: frequent samples can perturb the boot movies.
     * Install the handler now, but do not signal guest threads until later. */
    unsigned delay = 0;
    if (const char* after = getenv("PS3_PROF_AFTER")) {
        char* end = nullptr;
        const long seconds = strtol(after, &end, 10);
        if (end != after && !*end && seconds > 0 && seconds <= 3600)
            delay = static_cast<unsigned>(seconds);
    }
    if (delay) fprintf(stderr, "[prof] scheduled sampling after %u s\n", delay);
    std::thread([ms, every, delay] {
        if (delay) std::this_thread::sleep_for(std::chrono::seconds(delay));
        fprintf(stderr, "[prof] sampling every %u ms, report every %u s\n", ms, every);
        prof_loop(ms, every);
    }).detach();
}
#else
extern "C" void port_profiler_start(void) {}
#endif

#ifdef PS3_MINGW
extern "C" void port_host_wwatch_arm_ea(uint32_t) {}       /* the write watch is a tool of the Linux build */
#endif
