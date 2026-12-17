#pragma once
#include <uapi/statfs.h>

#ifdef __cplusplus
extern "C" {
#endif

int statfs(const char *path, struct statfs *buf);

#ifdef __cplusplus
}
#endif
