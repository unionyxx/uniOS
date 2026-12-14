#pragma once
#include <sys/types.h>
#include <uapi/fcntl.h>

#ifdef __cplusplus
extern "C" {
#endif

int open(const char *pathname, int flags, ...);
int creat(const char *pathname, mode_t mode);
int fcntl(int fd, int cmd, ...);

#ifdef __cplusplus
}
#endif
