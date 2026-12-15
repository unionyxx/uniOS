#pragma once

#include <stdint.h>
#include <uapi/time.h>

[[nodiscard]] int64_t sys_clock_gettime(int clockid, struct timespec *tp);
[[nodiscard]] int64_t sys_gettimeofday(struct timeval *tv, struct timezone *tz);
[[nodiscard]] int64_t sys_nanosleep(const struct timespec *req, struct timespec *rem);
[[nodiscard]] int64_t sys_pause();
