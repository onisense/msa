/* See ps3_mingw.h. */
#include "ps3_mingw.h"
#include <windows.h>
#include <errno.h>
#include <io.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <linux/futex.h>
#undef nanosleep
#undef usleep
#undef setenv
#undef syscall

static long long ticks(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static long long rate(void) { static long long f; if (!f) { LARGE_INTEGER q; QueryPerformanceFrequency(&q); f = q.QuadPart; } return f; }

/* Windows 10 1803 and later have timers of about half a millisecond; what is left after them is passed on to other threads.
 * A thread keeps its timer, Windows closes it with the process: guest threads are few and live long. */
static void sleep_ns(long long ns)
{
    if (ns <= 0) { SwitchToThread(); return; }
    static __thread HANDLE timer;
    const long long end = ticks() + ns * rate() / 1000000000ll;
    if (!timer) {
        timer = CreateWaitableTimerExW(NULL, NULL, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    }
    for (;;) {
        const long long left = (end - ticks()) * 1000000000ll / rate();
        if (left <= 0) return;
        if (left > 40000 && timer) {
            LARGE_INTEGER due; due.QuadPart = -(left > 1200000 ? left - 500000 : left) / 100;
            if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) { WaitForSingleObject(timer, INFINITE); continue; }
        }
        if (!SwitchToThread()) YieldProcessor();
    }
}
int ps3_mingw_nanosleep(const struct timespec* want, struct timespec* left)
{
    sleep_ns((long long)want->tv_sec * 1000000000ll + want->tv_nsec);
    if (left) left->tv_sec = 0, left->tv_nsec = 0;
    return 0;
}
int ps3_mingw_usleep(unsigned usec) { sleep_ns((long long)usec * 1000); return 0; }
int ps3_mingw_setenv(const char* name, const char* value, int overwrite)
{
    if (!overwrite && getenv(name)) return 0;
    return _putenv_s(name, value) ? -1 : 0;
}
int ps3_mingw_rename(const char* from, const char* to)
{
    if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING)) return 0;
    errno = EACCES; return -1;
}

/* gettid and the two private futex calls. WaitOnAddress counts in milliseconds: every caller treats the time as a safety net. */
long ps3_mingw_syscall(long what, ...)
{
    if (what == SYS_gettid) return (long)GetCurrentThreadId();
    if (what != SYS_futex) { errno = ENOSYS; return -1; }
    va_list a; va_start(a, what);
    void* const at = va_arg(a, void*); const int op = va_arg(a, int); unsigned val = va_arg(a, unsigned);
    const struct timespec* const t = va_arg(a, const struct timespec*); va_end(a);
    if (op == FUTEX_WAKE_PRIVATE) { if (val == 1) WakeByAddressSingle(at); else WakeByAddressAll(at); return 0; }
    DWORD ms = INFINITE;
    if (t) ms = (DWORD)(t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000);
    if (*(volatile unsigned*)at != val) { errno = EAGAIN; return -1; }
    if (WaitOnAddress(at, &val, 4, ms)) return 0;
    errno = ETIMEDOUT; return -1;
}

void* mmap(void* at, size_t size, int prot, int flags, int fd, long long offset)
{
    (void)prot;
    if (flags & MAP_ANONYMOUS) { void* p = VirtualAlloc(at, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); return p ? p : MAP_FAILED; }
    HANDLE m = CreateFileMappingW((HANDLE)_get_osfhandle(fd), NULL, PAGE_READONLY, 0, 0, NULL);
    if (!m) return MAP_FAILED;
    void* p = MapViewOfFile(m, FILE_MAP_READ, (DWORD)((unsigned long long)offset >> 32), (DWORD)offset, size);
    CloseHandle(m);
    return p ? p : MAP_FAILED;
}
int munmap(void* at, size_t size) { (void)size; return UnmapViewOfFile(at) || VirtualFree(at, 0, MEM_RELEASE) ? 0 : -1; }

void* dlopen(const char* name, int how) { (void)how; return (void*)LoadLibraryA(name); }
void* dlsym(void* lib, const char* name) { return (void*)(uintptr_t)GetProcAddress((HMODULE)lib, name); }
int   dlclose(void* lib) { return FreeLibrary((HMODULE)lib) ? 0 : -1; }
char* dlerror(void) { static char s[40]; snprintf(s, sizeof s, "error %lu", GetLastError()); return s; }
int   dladdr(const void* at, Dl_info* out)
{
    HMODULE m = NULL; memset(out, 0, sizeof *out);
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)at, &m)) return 0;
    out->dli_fbase = (void*)m; return 1;
}
int backtrace(void** out, int n) { return RtlCaptureStackBackTrace(1, (DWORD)n, out, NULL); }

void backtrace_symbols_fd(void* const* at, int n, int fd)
{
    char line[64];
    for (int i = 0; i < n; i++) (void)!_write(fd, line, (unsigned)snprintf(line, sizeof line, "  +0x%llx\n", (unsigned long long)((char*)at[i] - (char*)GetModuleHandleA(NULL))));
}

long sysconf(int what)
{
    if (what == _SC_CLK_TCK) return 10000000;                /* GetThreadTimes counts in 100 ns */
    SYSTEM_INFO i; GetSystemInfo(&i); return (long)i.dwNumberOfProcessors;
}
int sched_getcpu(void) { return (int)GetCurrentProcessorNumber(); }
ssize_t pread(int fd, void* to, size_t n, long long at)       /* moves the file's place, which its one caller does not mind */
{
    if (_lseeki64(fd, at, SEEK_SET) < 0) return -1;
    return _read(fd, to, (unsigned)n);
}
