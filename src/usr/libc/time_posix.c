#include <sys/time.h>
#include <sys/times.h>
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

int getitimer(int which, struct itimerval *value)
{
    return ret_int((int64_t)syscall2(SYS_GETITIMER, (uint64_t)which, (uint64_t)value));
}

int setitimer(int which, const struct itimerval *value, struct itimerval *old_value)
{
    return ret_int((int64_t)syscall3(SYS_SETITIMER, (uint64_t)which, (uint64_t)value, (uint64_t)old_value));
}

unsigned int alarm(unsigned int seconds)
{
    const struct itimerval requested = {.it_interval = {0, 0}, .it_value = {(time_t)seconds, 0}};
    struct itimerval previous = {0};
    if (setitimer(ITIMER_REAL, &requested, &previous) != 0)
        return 0;
    const uint64_t remaining = (uint64_t)previous.it_value.tv_sec + (previous.it_value.tv_usec != 0 ? 1ULL : 0ULL);
    return remaining > UINT32_MAX ? UINT32_MAX : (unsigned int)remaining;
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    return ret_int((int64_t)syscall2(SYS_NANOSLEEP, (uint64_t)req, (uint64_t)rem));
}

int pause(void)
{
    return ret_int((int64_t)syscall0(SYS_PAUSE));
}

clock_t times(struct tms *buffer)
{
    return (clock_t)ret_i64((int64_t)syscall1(SYS_TIMES, (uint64_t)buffer));
}
