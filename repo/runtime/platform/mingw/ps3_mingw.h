/* Included ahead of every file of a MinGW (llvm-mingw) build, see CMakeLists.txt.
 *
 * The Vulkan renderer, the lock-line code and the title's port were written and measured on Linux. On Windows they run
 * unchanged over the few system calls below; the rest of the runtime keeps its own Win32 branches. PS3_MINGW marks the
 * places where a "Linux only" piece is meant for this build too. No <windows.h> here: its names are everywhere. */
#ifndef PS3_MINGW_H
#define PS3_MINGW_H
#define PS3_MINGW 1
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#include <pthread_time.h>
#ifdef __cplusplus
extern "C" {
#endif
/* winpthreads sleeps in whole milliseconds; the title paces itself in tens of microseconds. */
int  ps3_mingw_nanosleep(const struct timespec* want, struct timespec* left);
int  ps3_mingw_usleep(unsigned usec);
int  ps3_mingw_setenv(const char* name, const char* value, int overwrite);
int  ps3_mingw_rename(const char* from, const char* to);          /* takes the place of an existing file, as POSIX has it */
long ps3_mingw_syscall(long what, ...);
long sysconf(int what);
int  sched_getcpu(void);
ssize_t pread(int fd, void* to, size_t n, long long at);
#ifdef __cplusplus
}
#endif
#define nanosleep(a, b)  ps3_mingw_nanosleep(a, b)
#define usleep(a)        ps3_mingw_usleep(a)
#define setenv(a, b, c)  ps3_mingw_setenv(a, b, c)
#define syscall          ps3_mingw_syscall
#define _SC_NPROCESSORS_ONLN 84
#define _SC_CLK_TCK 2
#define SYS_gettid       1
#define SYS_futex        2
#ifndef O_CLOEXEC
#define O_CLOEXEC  0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#endif
