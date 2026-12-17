#pragma once

#include <uapi/time.h>

#ifdef __cplusplus
extern "C" {
#endif

int gettimeofday(struct timeval *tv, struct timezone *tz);
int getitimer(int which, struct itimerval *value);
int setitimer(int which, const struct itimerval *value, struct itimerval *old_value);

// Sets the access and modification times in microseconds, or the current
// time for an entry whose pointers are both NULL.
int utimes(const char *path, const struct timeval times[2]);

#ifdef __cplusplus
}
#endif
