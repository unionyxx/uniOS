#pragma once
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct timespec
{
    time_t tv_sec;
    long tv_nsec;
};

struct timeval
{
    time_t tv_sec;
    suseconds_t tv_usec;
};

struct timezone
{
    int tz_minuteswest;
    int tz_dsttime;
};

/* Clock ids for clock_gettime and clock_nanosleep. */
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID 3
#define CLOCK_MONOTONIC_RAW 4
#define CLOCK_REALTIME_COARSE 5
#define CLOCK_MONOTONIC_COARSE 6

#define TIMER_ABSTIME 1
#define CLOCK_BOOTTIME 7

/* Which interval timer (getitimer/setitimer). */
#define ITIMER_REAL 0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF 2

struct itimerval
{
    struct timeval it_interval;
    struct timeval it_value;
};

struct itimerspec
{
    struct timespec it_interval;
    struct timespec it_value;
};

struct tms
{
    clock_t tms_utime;
    clock_t tms_stime;
    clock_t tms_cutime;
    clock_t tms_cstime;
};

/* Times are returned in ticks (TIMER_HZ per second, see get_sysinfo). */
#define CLK_TCK 1000

#ifdef __cplusplus
}
#endif
