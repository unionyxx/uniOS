#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/time/posix_time.h>
#include <kernel/time/timekeeping.h>
#include <kernel/time/wallclock.h>
#include <kernel/user_ptr.h>
#include <uapi/errno.h>

namespace {

constexpr uint64_t kNsPerSecond = 1000000000ULL;
constexpr uint64_t kNsPerMillisecond = 1000000ULL;

template <typename T>
[[nodiscard]] bool read_user(T *out, const T *ptr)
{
    if (!validate_user_ptr(ptr, sizeof(T), false))
        return false;
    KSTAC();
    const bool copied = safe_copy_from_user(out, ptr, sizeof(T));
    KCLAC();
    return copied;
}

template <typename T>
[[nodiscard]] bool write_user(T *ptr, const T &value)
{
    if (!validate_user_ptr(ptr, sizeof(T), true))
        return false;
    KSTAC();
    const bool copied = safe_copy_to_user(ptr, &value, sizeof(value));
    KCLAC();
    return copied;
}

void split_ns(uint64_t ns, struct timespec *out)
{
    out->tv_sec = static_cast<time_t>(ns / kNsPerSecond);
    out->tv_nsec = static_cast<long>(ns % kNsPerSecond);
}

} // namespace

[[nodiscard]] int64_t sys_clock_gettime(int clockid, struct timespec *tp)
{
    uint64_t ns = 0;
    switch (clockid) {
        case CLOCK_REALTIME:
        case CLOCK_REALTIME_COARSE:
            ns = wallclock_utc_ns();
            break;
        case CLOCK_MONOTONIC:
        case CLOCK_MONOTONIC_RAW:
        case CLOCK_MONOTONIC_COARSE:
        case CLOCK_BOOTTIME:
            ns = timekeeping_monotonic_ns();
            break;
        default:
            return -EINVAL;
    }

    struct timespec out = {};
    split_ns(ns, &out);
    return write_user(tp, out) ? 0 : -EFAULT;
}

[[nodiscard]] int64_t sys_gettimeofday(struct timeval *tv, struct timezone *tz)
{
    if (tv) {
        const uint64_t ns = wallclock_utc_ns();
        struct timeval out = {};
        out.tv_sec = static_cast<time_t>(ns / kNsPerSecond);
        out.tv_usec = static_cast<suseconds_t>((ns % kNsPerSecond) / 1000ULL);
        if (!write_user(tv, out))
            return -EFAULT;
    }
    if (tz) {
        // The timezone argument is obsolete. The configured civil-time zone
        // is available through SYS_GETTIME; there is no separate DST state
        // to report through this interface.
        struct timezone out = {};
        if (!write_user(tz, out))
            return -EFAULT;
    }
    return 0;
}

[[nodiscard]] int64_t sys_nanosleep(const struct timespec *req, struct timespec *rem)
{
    struct timespec in = {};
    if (!read_user(&in, req))
        return -EFAULT;
    if (in.tv_sec < 0 || in.tv_nsec < 0 || in.tv_nsec >= static_cast<long>(kNsPerSecond))
        return -EINVAL;

    const uint64_t sec = static_cast<uint64_t>(in.tv_sec);
    const uint64_t nsec = static_cast<uint64_t>(in.tv_nsec);
    if (sec > (UINT64_MAX - nsec) / kNsPerSecond)
        return -EINVAL;
    const uint64_t requested_ns = sec * kNsPerSecond + nsec;
    if (requested_ns == 0)
        return 0;

    Process *p = process_get_current();
    if (!p)
        return -EPERM;
    const uint64_t start = timekeeping_monotonic_ns();
    uint64_t remaining_ns = requested_ns;
    while (remaining_ns != 0) {
        const uint64_t ms = remaining_ns / kNsPerMillisecond + (remaining_ns % kNsPerMillisecond != 0 ? 1ULL : 0ULL);
        scheduler_sleep_ms(ms);
        const uint64_t now = timekeeping_monotonic_ns();
        const uint64_t elapsed_ns = now > start ? now - start : 0;
        if (elapsed_ns >= requested_ns)
            return 0;
        remaining_ns = requested_ns - elapsed_ns;

        if (scheduler_signal_pending(p)) {
            if (rem) {
                struct timespec left = {};
                split_ns(remaining_ns, &left);
                if (!write_user(rem, left))
                    return -EFAULT;
            }
            return -EINTR;
        }
    }
    return 0;
}

[[nodiscard]] int64_t sys_pause()
{
    Process *p = process_get_current();
    if (!p)
        return -EPERM;
    while (!scheduler_signal_pending(p))
        scheduler_sleep_ms(1000);
    return -EINTR;
}
