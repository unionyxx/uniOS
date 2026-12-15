#include <sys/time.h>
#include <uapi/syscalls.h>

#include "err.h"
#include "syscall.h"
#include "time.h"
#include "unistd.h"

int clock_gettime(clockid_t clockid, struct timespec *tp)
{
    return ret_int((int64_t)syscall2(SYS_CLOCK_GETTIME, (uint64_t)clockid, (uint64_t)tp));
}

int gettimeofday(struct timeval *tv, struct timezone *tz)
{
    return ret_int((int64_t)syscall2(SYS_GETTIMEOFDAY, (uint64_t)tv, (uint64_t)tz));
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    return ret_int((int64_t)syscall2(SYS_NANOSLEEP, (uint64_t)req, (uint64_t)rem));
}

int pause(void)
{
    return ret_int((int64_t)syscall0(SYS_PAUSE));
}
