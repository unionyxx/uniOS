#pragma once

#include <stdint.h>
#include <uapi/time.h>

[[nodiscard]] int64_t sys_clock_gettime(int clockid, struct timespec *tp);
[[nodiscard]] int64_t sys_gettimeofday(struct timeval *tv, struct timezone *tz);
[[nodiscard]] int64_t sys_getitimer(int which, struct itimerval *value);
[[nodiscard]] int64_t sys_setitimer(int which, const struct itimerval *value, struct itimerval *old_value);
// Expire ITIMER_REAL timers. The scheduler calls this with g_sched_lock held.
void posix_time_expire_real_timers();
[[nodiscard]] int64_t sys_nanosleep(const struct timespec *req, struct timespec *rem);
[[nodiscard]] int64_t sys_pause();
