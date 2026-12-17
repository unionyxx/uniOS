#include "pthread.h"

#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <time.h>
#include <uapi/syscalls.h>
#include <uapi/syscalls_ext.h>
#include <uapi/tcb.h>

#include "syscall.h"
#include "unistd.h"

/* Stack geometry: one anonymous RW mapping per thread with a PROT_NONE guard
 * page below the requested stack. SYS_THREAD_EXIT unmaps the recorded range,
 * so the whole mapping belongs to the thread and is reclaimed without a join. */
#define PTHREAD_GUARD_SIZE 0x1000ULL
#define PTHREAD_PAGE_SIZE 0x1000ULL

_Static_assert(PTHREAD_GUARD_SIZE == PTHREAD_PAGE_SIZE, "the guard is exactly one page");

int pthread_attr_init(pthread_attr_t *attr)
{
    if (!attr)
        return EINVAL;
    attr->stack_size = PTHREAD_STACK_DEFAULT;
    attr->detach_state = PTHREAD_CREATE_JOINABLE;
    return 0;
}

int pthread_attr_destroy(pthread_attr_t *attr)
{
    return attr ? 0 : EINVAL;
}

int pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate)
{
    if (!attr || (detachstate != PTHREAD_CREATE_JOINABLE && detachstate != PTHREAD_CREATE_DETACHED))
        return EINVAL;
    attr->detach_state = detachstate;
    return 0;
}

int pthread_attr_getdetachstate(const pthread_attr_t *attr, int *detachstate)
{
    if (!attr || !detachstate)
        return EINVAL;
    *detachstate = attr->detach_state;
    return 0;
}

int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize)
{
    if (!attr || stacksize < PTHREAD_STACK_MIN)
        return EINVAL;
    attr->stack_size = stacksize;
    return 0;
}

int pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize)
{
    if (!attr || !stacksize)
        return EINVAL;
    *stacksize = attr->stack_size;
    return 0;
}

/* The kernel builds the entry frame from the caller's live syscall frame, so
 * the thread starts with the caller's real segments (CS 0x23, SS 0x1B,
 * RFLAGS 0x202) - nothing is fabricated here. When fn returns, the shim
 * address at the entry rsp bounces its return value into pthread_exit. */
extern void __thread_exit_shim(void);

int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    if (!thread || !fn)
        return EINVAL;

    const pthread_attr_t *attributes = attr;
    const int detach_state = attributes ? attributes->detach_state : PTHREAD_CREATE_JOINABLE;
    if (detach_state != PTHREAD_CREATE_JOINABLE && detach_state != PTHREAD_CREATE_DETACHED)
        return EINVAL;
    size_t stack_size = attributes && attributes->stack_size != 0 ? attributes->stack_size : PTHREAD_STACK_DEFAULT;
    if (stack_size < PTHREAD_STACK_MIN || stack_size > SIZE_MAX - PTHREAD_GUARD_SIZE - (PTHREAD_PAGE_SIZE - 1))
        return EINVAL;
    stack_size = (stack_size + PTHREAD_PAGE_SIZE - 1) & ~(PTHREAD_PAGE_SIZE - 1);
    const size_t map_size = stack_size + PTHREAD_GUARD_SIZE;

    uint8_t *base = mmap(NULL, (size_t)map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
        return errno;

    if (mprotect(base, (size_t)PTHREAD_GUARD_SIZE, PROT_NONE) != 0) {
        const int err = errno;
        munmap(base, (size_t)map_size);
        return err;
    }

    const uint64_t top = (uint64_t)(uintptr_t)base + map_size;
    /* fn's return address: entering with rsp = top - 8 keeps the SysV entry
     * alignment (rsp % 16 == 8) and makes a plain return fall into the shim. */
    *(uint64_t *)(uintptr_t)(top - 8) = (uint64_t)(uintptr_t)__thread_exit_shim;

    /* arg4 is the create-flags word; arg5/arg6 record the stack range for
     * the exit-time self-unmap. */
    const uint64_t create_flags = detach_state == PTHREAD_CREATE_DETACHED ? THREAD_DETACHED : 0;
    int64_t tid = (int64_t)syscall6(SYS_THREAD_CREATE, (uint64_t)(uintptr_t)fn, (uint64_t)(uintptr_t)arg, top - 8,
                                    create_flags, (uint64_t)(uintptr_t)base, map_size);
    if (tid < 0) {
        munmap(base, (size_t)map_size);
        return (int)-tid; // the raw call answers -errno
    }

    *thread = (pthread_t)tid;
    return 0;
}

int pthread_join(pthread_t thread, void **retval)
{
    // The kernel waits for the thread and hands back the full 64-bit value
    // it passed to pthread_exit; EINTR is retried so a signal cannot make
    // the join fail with the thread still running.
    uint64_t value = 0;
    int64_t r;
    do {
        r = (int64_t)syscall2(SYS_THREAD_JOIN, thread, (uint64_t)&value);
    } while (r == -EINTR);
    if (r < 0)
        return (int)-r;
    if (retval)
        *retval = (void *)(uintptr_t)value;
    return 0;
}

void pthread_exit(void *retval)
{
    /* The value travels through the 32-bit exit status channel. */
    syscall1(SYS_THREAD_EXIT, (uint64_t)(intptr_t)retval);
    while (1)
        ; // unreachable: the thread never returns from the exit syscall
}

int pthread_detach(pthread_t thread)
{
    const int64_t r = (int64_t)syscall1(SYS_THREAD_DETACH, thread);
    return r < 0 ? (int)-r : 0;
}

pthread_t pthread_self(void)
{
    /* The kernel installs a TCB at the fs base for every user thread (the
     * always-TCB invariant), so the tid is one segmented load away - no
     * syscall, no failure path. */
    void *tcb;
    __asm__ __volatile__("movq %%fs:0x0, %0" : "=r"(tcb));
    return (pthread_t)((UniTcb *)tcb)->tid;
}

int pthread_equal(pthread_t t1, pthread_t t2)
{
    return t1 == t2;
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset)
{
    const int64_t r =
        (int64_t)syscall4(SYS_SIGPROCMASK, (uint64_t)how, (uint64_t)set, (uint64_t)oldset, sizeof(sigset_t));
    return r < 0 ? (int)-r : 0;
}

int pthread_kill(pthread_t thread, int sig)
{
    const int64_t r = (int64_t)syscall3(SYS_TGKILL, (uint64_t)getpid(), thread, (uint64_t)sig);
    return r < 0 ? (int)-r : 0;
}

/* ---- Synchronization primitives --------------------------------------- */

/* Kernel futex contract (src/kernel/sync/futex.cpp), which these algorithms
 * are built against:
 *  - WAIT re-checks the expected value under the bucket lock and returns
 *    -11 (EAGAIN) without sleeping when it moved. That closes the
 *    record-then-park window: anything that changes the word between a
 *    waiter's read and its park shows up as EAGAIN, never as a lost wake.
 *  - WAKE is word-matched: it reaches only waiters parked on the exact
 *    same 32-bit futex word and returns how many it woke. A woken waiter
 *    whose expected value went stale simply re-runs its loop (a spurious
 *    wakeup, which POSIX allows).
 *  - WAIT's 4th argument is the timeout: 0 = forever, expiry = -110, a
 *    full timed-wait table = -28 (ENOSPC). */

int pthread_mutex_init(pthread_mutex_t *mutex, const void *attr)
{
    (void)attr;
    if (!mutex)
        return EINVAL;
    mutex->state = 0;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *mutex)
{
    return mutex ? 0 : EINVAL;
}

int pthread_mutex_lock(pthread_mutex_t *mutex)
{
    if (!mutex)
        return EINVAL;
    /* Fast path: 0 -> 1, locked with no waiters. */
    if (__sync_val_compare_and_swap(&mutex->state, 0u, 1u) == 0u)
        return 0;

    for (;;) {
        uint32_t state = mutex->state;
        if (state == 0u) {
            /* Acquire straight into the contended state: we (and possibly
             * others) have been waiting, so unlockers must keep waking. */
            if (__sync_val_compare_and_swap(&mutex->state, 0u, 2u) == 0u)
                return 0;
        } else {
            /* 1 -> 2 tells the unlocker a waiter exists; then park on 2.
             * A racing unlocker makes the CAS fail - re-evaluate instead
             * of parking on a state that just went away. */
            if (state == 1u && __sync_val_compare_and_swap(&mutex->state, 1u, 2u) != 1u)
                continue;
            futex(&mutex->state, FUTEX_WAIT, 2u);
        }
    }
}

int pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    if (!mutex)
        return EINVAL;
    /* 1 -> 0 uncontended; 2 -> 0 hands off: one woken waiter re-acquires
     * via CAS(0 -> 2), which re-arms the wake for the next unlock. The
     * exchange is a full barrier publishing the critical section's writes;
     * a wake that finds no waiter parked on this word is the benign
     * lost-wake race - the would-be waiter is still before its park and
     * gets EAGAIN instead. Unlocking what was already unlocked (0 -> 0,
     * no state change) reports the error instead of waking. */
    uint32_t prev = __sync_lock_test_and_set(&mutex->state, 0u);
    if (prev == 0u)
        return EPERM; // the mutex was not held
    if (prev == 2u)
        futex(&mutex->state, FUTEX_WAKE, 1u);
    return 0;
}

int pthread_mutex_trylock(pthread_mutex_t *mutex)
{
    if (!mutex)
        return EINVAL;
    if (__sync_val_compare_and_swap(&mutex->state, 0u, 1u) == 0u)
        return 0;
    return EBUSY;
}

int pthread_cond_init(pthread_cond_t *cond, const void *attr)
{
    (void)attr;
    if (!cond)
        return EINVAL;
    cond->seq = 0;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *cond)
{
    return cond ? 0 : EINVAL;
}

int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    if (!cond || !mutex)
        return EINVAL;
    uint32_t seq = cond->seq;
    pthread_mutex_unlock(mutex);
    /* Any return is a valid outcome: a real wake, EAGAIN (a signal bumped
     * seq after we recorded it - it was meant for us), or a spurious wake.
     * The caller's predicate loop is the actual synchronization. */
    futex(&cond->seq, FUTEX_WAIT, seq);
    return pthread_mutex_lock(mutex);
}

int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *abstime)
{
    if (!cond || !mutex || !abstime || abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L)
        return EINVAL;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        return errno;
    const bool expired =
        abstime->tv_sec < now.tv_sec || (abstime->tv_sec == now.tv_sec && abstime->tv_nsec <= now.tv_nsec);
    uint64_t timeout_ms = 0;
    if (!expired) {
        uint64_t seconds = (uint64_t)(abstime->tv_sec - now.tv_sec);
        long nanoseconds = abstime->tv_nsec - now.tv_nsec;
        if (nanoseconds < 0) {
            seconds--;
            nanoseconds += 1000000000L;
        }
        if (seconds > (UINT64_MAX - 999u) / 1000u)
            timeout_ms = UINT64_MAX;
        else
            timeout_ms = seconds * 1000u + ((uint64_t)nanoseconds + 999999u) / 1000000u;
    }

    uint32_t seq = cond->seq;
    pthread_mutex_unlock(mutex);
    const int err = expired ? -ETIMEDOUT : futex_wait_timeout(&cond->seq, seq, timeout_ms);
    const int lock_err = pthread_mutex_lock(mutex);
    if (lock_err != 0)
        return lock_err;
    /* Only the kernel deadline walker reports ETIMEDOUT. EAGAIN and EINTR
     * both end as a successful (possibly spurious) wait - the caller
     * re-checks its predicate. ENOSPC means the timed-wait registry refused
     * the registration and the wait never started: propagate it, or a
     * refused wait silently turns the caller's deadline loop into a busy
     * spin. */
    if (err == -ETIMEDOUT)
        return ETIMEDOUT;
    if (err == -ENOSPC)
        return ENOSPC;
    return 0;
}

int pthread_cond_signal(pthread_cond_t *cond)
{
    if (!cond)
        return EINVAL;
    /* Bump before waking: the bump invalidates every recorded wait value,
     * so an in-flight waiter that has not parked yet returns EAGAIN rather
     * than sleeping through this signal. */
    __sync_fetch_and_add(&cond->seq, 1u);
    futex(&cond->seq, FUTEX_WAKE, 1u);
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t *cond)
{
    if (!cond)
        return EINVAL;
    __sync_fetch_and_add(&cond->seq, 1u);
    /* The kernel futex implements WAIT/WAKE only - no requeue - so wake
     * every waiter here and let each re-acquire the mutex through its own
     * contended path: the end state a requeue would produce, at
     * thundering-herd cost. */
    futex(&cond->seq, FUTEX_WAKE, 0x7FFFFFFFu);
    return 0;
}

int pthread_once(pthread_once_t *once, void (*fn)(void))
{
    if (!once || !fn)
        return EINVAL;
    if (*once == 2u) {
        /* Acquire pair for the initializer's release, so fn's writes are
         * visible before anything this thread does after the call. */
        __sync_synchronize();
        return 0;
    }
    if (__sync_val_compare_and_swap(once, 0u, 1u) == 0u) {
        fn();
        /* A locked op publishes the done state: full barrier, so every
         * write fn made is visible before the flag, and atomic, so no
         * reader observes a torn transition. */
        __sync_val_compare_and_swap(once, 1u, 2u);
        futex(once, FUTEX_WAKE, 0x7FFFFFFFu);
        return 0;
    }
    /* Another thread is running the initializer: sleep on the running
     * state - the 1 -> 2 transition turns the value check into EAGAIN and
     * exits the loop (a plain read of 2 exits it without parking at all). */
    while (*once != 2u)
        futex(once, FUTEX_WAIT, 1u);
    __sync_synchronize();
    return 0;
}

/* Rwlock word: bits 0-29 = active readers, bit 30 = a writer holds the
 * lock, bit 31 = a writer wants it. The wanting bit makes arriving readers
 * queue behind the waiter instead of starving it. Sleepers only ever park
 * on values where the lock is held (readers > 0 or writer set), so every
 * release-to-idle invalidates or wakes them; a waiter parked on a stale
 * value re-runs its loop when woken. */
#define RWLOCK_RD_MASK 0x3FFFFFFFu
#define RWLOCK_WRITER 0x40000000u
#define RWLOCK_WWAIT 0x80000000u
#define RWLOCK_WAKE_ALL 0x7FFFFFFFu

int pthread_rwlock_init(pthread_rwlock_t *rwlock, const void *attr)
{
    (void)attr;
    if (!rwlock)
        return EINVAL;
    rwlock->state = 0;
    return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *rwlock)
{
    return rwlock ? 0 : EINVAL;
}

int pthread_rwlock_rdlock(pthread_rwlock_t *rwlock)
{
    if (!rwlock)
        return EINVAL;
    for (;;) {
        uint32_t state = rwlock->state;
        if ((state & (RWLOCK_WRITER | RWLOCK_WWAIT)) == 0u) {
            if (__sync_val_compare_and_swap(&rwlock->state, state, state + 1u) == state)
                return 0;
            continue; // a writer arrived: re-evaluate before queueing
        }
        futex(&rwlock->state, FUTEX_WAIT, state);
    }
}

int pthread_rwlock_wrlock(pthread_rwlock_t *rwlock)
{
    if (!rwlock)
        return EINVAL;
    for (;;) {
        uint32_t state = rwlock->state;
        if ((state & (RWLOCK_RD_MASK | RWLOCK_WRITER)) == 0u) {
            /* Acquiring clears the wanting bit: we are the writer now. */
            if (__sync_val_compare_and_swap(&rwlock->state, state, RWLOCK_WRITER) == state)
                return 0;
            continue;
        }
        if ((state & RWLOCK_WWAIT) == 0u) {
            if (__sync_val_compare_and_swap(&rwlock->state, state, state | RWLOCK_WWAIT) != state)
                continue; // state moved: re-evaluate
            state |= RWLOCK_WWAIT;
        }
        futex(&rwlock->state, FUTEX_WAIT, state);
    }
}

int pthread_rwlock_tryrdlock(pthread_rwlock_t *rwlock)
{
    if (!rwlock)
        return EINVAL;
    for (;;) {
        uint32_t state = rwlock->state;
        if (state & (RWLOCK_WRITER | RWLOCK_WWAIT))
            return EBUSY;
        if (__sync_val_compare_and_swap(&rwlock->state, state, state + 1u) == state)
            return 0;
    }
}

int pthread_rwlock_trywrlock(pthread_rwlock_t *rwlock)
{
    if (!rwlock)
        return EINVAL;
    for (;;) {
        uint32_t state = rwlock->state;
        if (state & (RWLOCK_RD_MASK | RWLOCK_WRITER))
            return EBUSY;
        if (__sync_val_compare_and_swap(&rwlock->state, state, RWLOCK_WRITER) == state)
            return 0;
    }
}

int pthread_rwlock_unlock(pthread_rwlock_t *rwlock)
{
    if (!rwlock)
        return EINVAL;
    uint32_t state = rwlock->state;
    if (state & RWLOCK_WRITER) {
        /* Drop the writer bit, keep the wanting-writer hint (other writers
         * may be queued). The CAS can only race a waiter setting the hint
         * - the writer bit itself is ours until we clear it. Unlock by a
         * non-holder would clear the holder's bit here: undetectable
         * without owner tracking, which this one-word design carries none
         * of (the detectable idle case below reports -1). */
        for (;;) {
            uint32_t cur = rwlock->state;
            if (__sync_val_compare_and_swap(&rwlock->state, cur, cur & ~RWLOCK_WRITER) == cur)
                break;
        }
        futex(&rwlock->state, FUTEX_WAKE, RWLOCK_WAKE_ALL);
        return 0;
    }
    if ((state & RWLOCK_RD_MASK) == 0u)
        return EPERM; // not read-held (no owner tracking to say more)
    /* The subtraction cannot borrow into the writer bits: read-held means
     * the low field is nonzero, and the high bits only change under their
     * own CAS rules. */
    uint32_t prev = __sync_fetch_and_sub(&rwlock->state, 1u);
    if ((prev & RWLOCK_RD_MASK) == 1u)
        futex(&rwlock->state, FUTEX_WAKE, RWLOCK_WAKE_ALL); // last reader out
    return 0;
}
