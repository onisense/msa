#pragma once
#include <stddef.h>
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 32
#define MAP_NORESERVE 0x4000
#define MAP_FAILED ((void*)-1)
/* anonymous read-write memory, or a whole file for reading */
void* mmap(void* at, size_t size, int prot, int flags, int fd, long long offset);
int   munmap(void* at, size_t size);
#ifdef __cplusplus
}
#endif
