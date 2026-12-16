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
constexpr uint64_t kNsPerMicrosecond = 1000ULL;
uint64_t g_real_timer_next_ns = UINT64_MAX;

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

[[nodiscard]] bool timeval_to_ns(const struct timeval &value, uint64_t *out)
{
    if (value.tv_sec < 0 || value.tv_usec < 0 || value.tv_usec >= 1000000)
        return false;
    const uint64_t sec = static_cast<uint64_t>(value.tv_sec);
    const uint64_t usec = static_cast<uint64_t>(value.tv_usec);
    if (sec > (UINT64_MAX - usec * kNsPerMicrosecond) / kNsPerSecond)
        return false;
    *out = sec * kNsPerSecond + usec * kNsPerMicrosecond;
    return true;
}

void ns_to_timeval(uint64_t ns, struct timeval *out, bool round_up)
{
    out->tv_sec = static_cast<time_t>(ns / kNsPerSecond);
    uint64_t remainder = ns % kNsPerSecond;
    if (round_up && remainder % kNsPerMicrosecond != 0) {
        remainder += kNsPerMicrosecond - remainder % kNsPerMicrosecond;
        if (remainder == kNsPerSecond) {
            out->tv_sec++;
            remainder = 0;
        }
    }
    out->tv_usec = static_cast<suseconds_t>(remainder / kNsPerMicrosecond);
}

void current_real_timer(const Process *p, uint64_t now_ns, struct itimerval *out)
{
    const uint64_t deadline = __atomic_load_n(&p->real_timer_deadline_ns, __ATOMIC_ACQUIRE);
    const uint64_t interval = __atomic_load_n(&p->real_timer_interval_ns, __ATOMIC_ACQUIRE);
    const uint64_t remaining = deadline > now_ns ? deadline - now_ns : 0;
    ns_to_timeval(interval, &out->it_interval, false);
    ns_to_timeval(remaining, &out->it_value, true);
}

void recompute_real_timer_next_locked()
{
    uint64_t next = UINT64_MAX;
    Process *scan = scheduler_get_process_list();
    if (scan) {
        do {
            const uint64_t deadline = scan->real_timer_deadline_ns;
            if (scan->state != ProcessState_Zombie && deadline != 0 && deadline < next)
                next = deadline;
            scan = scan->next;
        } while (scan != scheduler_get_process_list());
    }
    __atomic_store_n(&g_real_timer_next_ns, next, __ATOMIC_RELEASE);
}

[[nodiscard]] uint64_t following_period(uint64_t deadline, uint64_t interval, uint64_t now_ns)
{
    if (interval == 0)
        return 0;
    const uint64_t periods = (now_ns - deadline) / interval + 1;
    if (periods > (UINT64_MAX - deadline) / interval)
        return UINT64_MAX;
    return deadline + periods * interval;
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

[[nodiscard]] int64_t sys_getitimer(int which, struct itimerval *value)
{
    if (which != ITIMER_REAL)
        return (which == ITIMER_VIRTUAL || which == ITIMER_PROF) ? -ENOSYS : -EINVAL;
    if (!value)
        return -EFAULT;

    Process *p = process_get_current();
    if (!p)
        return -EPERM;
    struct itimerval out = {};
    current_real_timer(p, timekeeping_monotonic_ns(), &out);
    return write_user(value, out) ? 0 : -EFAULT;
}

[[nodiscard]] int64_t sys_setitimer(int which, const struct itimerval *value, struct itimerval *old_value)
{
    if (which != ITIMER_REAL)
        return (which == ITIMER_VIRTUAL || which == ITIMER_PROF) ? -ENOSYS : -EINVAL;
    if (!value)
        return -EFAULT;

    struct itimerval requested = {};
    if (!read_user(&requested, value))
        return -EFAULT;
    uint64_t interval_ns = 0;
    uint64_t value_ns = 0;
    if (!timeval_to_ns(requested.it_interval, &interval_ns) || !timeval_to_ns(requested.it_value, &value_ns))
        return -EINVAL;

    Process *p = process_get_current();
    if (!p)
        return -EPERM;
    const uint64_t now_ns = timekeeping_monotonic_ns();
    struct itimerval previous = {};
    current_real_timer(p, now_ns, &previous);
    if (old_value && !write_user(old_value, previous))
        return -EFAULT;

    uint64_t deadline_ns = 0;
    if (value_ns != 0)
        deadline_ns = value_ns > UINT64_MAX - now_ns ? UINT64_MAX : now_ns + value_ns;

    const uint64_t flags = scheduler_big_lock_irqsave();
    Process *scan = scheduler_get_process_list();
    if (scan) {
        do {
            if (scan->leader_pid == p->leader_pid) {
                __atomic_store_n(&scan->real_timer_interval_ns, interval_ns, __ATOMIC_RELEASE);
                __atomic_store_n(&scan->real_timer_deadline_ns, deadline_ns, __ATOMIC_RELEASE);
            }
            scan = scan->next;
        } while (scan != scheduler_get_process_list());
    }
    recompute_real_timer_next_locked();
    scheduler_big_unlock_irqrestore(flags);
    if (deadline_ns != 0)
        scheduler_notify_idle_cpus();
    return 0;
}

void posix_time_expire_real_timers()
{
    if (__atomic_load_n(&g_real_timer_next_ns, __ATOMIC_ACQUIRE) == UINT64_MAX)
        return;
    const uint64_t now_ns = timekeeping_monotonic_ns();
    if (now_ns < __atomic_load_n(&g_real_timer_next_ns, __ATOMIC_ACQUIRE))
        return;

    uint64_t next = UINT64_MAX;
    Process *scan = scheduler_get_process_list();
    if (scan) {
        Process *const first = scan;
        do {
            Process *member = scan;
            scan = scan->next;
            const uint64_t deadline = member->real_timer_deadline_ns;
            if (member->state == ProcessState_Zombie || deadline == 0)
                continue;
            if (deadline > now_ns) {
                if (deadline < next)
                    next = deadline;
                continue;
            }

            const uint64_t group = member->leader_pid;
            const uint64_t next_deadline = following_period(deadline, member->real_timer_interval_ns, now_ns);
            Process *update = first;
            do {
                if (update->leader_pid == group) {
                    update->real_timer_deadline_ns = next_deadline;
                    if (next_deadline == 0)
                        update->real_timer_interval_ns = 0;
                }
                update = update->next;
            } while (update != first);
            if (next_deadline != 0 && next_deadline < next)
                next = next_deadline;

            signal_send_locked(signal_group_target_locked(group, SIGALRM), SIGALRM);
        } while (scan != first);
    }
    __atomic_store_n(&g_real_timer_next_ns, next, __ATOMIC_RELEASE);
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
