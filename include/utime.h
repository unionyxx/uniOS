#pragma once
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

// The older form of utimensat, with whole seconds.
struct utimbuf
{
    time_t actime;
    time_t modtime;
};

// Sets both times, or the current time when `times` is NULL.
int utime(const char *path, const struct utimbuf *times);

#ifdef __cplusplus
}
#endif
