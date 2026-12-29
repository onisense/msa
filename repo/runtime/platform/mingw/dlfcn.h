#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#define RTLD_NOW 2
#define RTLD_LOCAL 0
typedef struct { const char* dli_fname; void* dli_fbase; const char* dli_sname; void* dli_saddr; } Dl_info;
void* dlopen(const char* name, int how);
void* dlsym(void* lib, const char* name);
int   dlclose(void* lib);
char* dlerror(void);
int   dladdr(const void* at, Dl_info* out);
#ifdef __cplusplus
}
#endif
