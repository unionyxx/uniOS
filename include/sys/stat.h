#pragma once
#include <sys/types.h>
#include <uapi/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

int fstat(int fd, struct stat *buf);
int mkdir(const char *pathname, mode_t mode);

#ifdef __cplusplus
}
#endif
