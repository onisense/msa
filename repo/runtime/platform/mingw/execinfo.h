#pragma once
#ifdef __cplusplus
extern "C" {
#endif
int backtrace(void** out, int n);
void backtrace_symbols_fd(void* const* at, int n, int fd);
#ifdef __cplusplus
}
#endif
