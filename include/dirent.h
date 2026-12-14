#pragma once
#include <sys/types.h>
#include <uapi/dirent.h>

#ifdef __cplusplus
extern "C" {
#endif

// Directory streams over getdents64: readdir returns one record at a time
// from a buffer refilled by the kernel, NULL at the end of the directory
// or on error (errno distinguishes the two: it is left unchanged at the end).
typedef struct DIR DIR;

DIR *opendir(const char *name);
DIR *fdopendir(int fd);
struct dirent *readdir(DIR *dir);
long telldir(DIR *dir);
void seekdir(DIR *dir, long loc);
void rewinddir(DIR *dir);
int closedir(DIR *dir);
int dirfd(DIR *dir);

#ifdef __cplusplus
}
#endif
