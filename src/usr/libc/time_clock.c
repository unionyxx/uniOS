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

int clock_getres(clockid_t clockid, struct timespec *res)
{
    if (!res) {
        errno = EFAULT;
        return -1;
    }
    struct timespec now;
    if (clock_gettime(clockid, &now) != 0)
        return -1;
    res->tv_sec = 0;
    res->tv_nsec = 1000000;
    return 0;
}

int clock_nanosleep(clockid_t clockid, int flags, const struct timespec *req, struct timespec *rem)
{
    if (!req || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L || (flags != 0 && flags != TIMER_ABSTIME))
        return EINVAL;
    struct timespec now;
    if (clock_gettime(clockid, &now) != 0)
        return errno;
    if (flags == 0)
        return nanosleep(req, rem) == 0 ? 0 : errno;
    if (req->tv_sec < now.tv_sec || (req->tv_sec == now.tv_sec && req->tv_nsec <= now.tv_nsec))
        return 0;

    struct timespec relative = {.tv_sec = req->tv_sec - now.tv_sec, .tv_nsec = req->tv_nsec - now.tv_nsec};
    if (relative.tv_nsec < 0) {
        relative.tv_sec--;
        relative.tv_nsec += 1000000000L;
    }
    return nanosleep(&relative, rem) == 0 ? 0 : errno;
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

unsigned int sleep(unsigned int seconds)
{
    if (seconds == 0)
        return 0;
    const struct timespec request = {.tv_sec = (time_t)seconds, .tv_nsec = 0};
    struct timespec remaining = {0};
    if (nanosleep(&request, &remaining) == 0)
        return 0;
    if (errno != EINTR)
        return seconds;
    const unsigned int whole = remaining.tv_sec > (time_t)UINT32_MAX ? UINT32_MAX : (unsigned int)remaining.tv_sec;
    return whole < UINT32_MAX && remaining.tv_nsec > 0 ? whole + 1 : whole;
}

int usleep(useconds_t usec)
{
    if (usec >= 1000000) {
        errno = EINVAL;
        return -1;
    }
    const struct timespec request = {.tv_sec = 0, .tv_nsec = (long)usec * 1000};
    return nanosleep(&request, NULL);
}

int pause(void)
{
    return ret_int((int64_t)syscall0(SYS_PAUSE));
}

clock_t times(struct tms *buffer)
{
    return (clock_t)ret_i64((int64_t)syscall1(SYS_TIMES, (uint64_t)buffer));
}
