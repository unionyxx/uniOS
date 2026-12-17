#pragma once
#include <sys/types.h>
#include <uapi/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

int stat(const char *path, struct stat *buf);
int lstat(const char *path, struct stat *buf);
int fstat(int fd, struct stat *buf);
int mkdir(const char *pathname, mode_t mode);
mode_t umask(mode_t mask);

#ifdef __cplusplus
}
#endif
