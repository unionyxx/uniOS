#pragma once

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* pthread_t is the kernel pid of the thread. */
typedef uint64_t pthread_t;

#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1
#define PTHREAD_STACK_MIN 16384UL
#define PTHREAD_STACK_DEFAULT 0x20000UL

typedef struct
{
    uint64_t stack_size;
    int detach_state;
} pthread_attr_t;

int pthread_attr_init(pthread_attr_t *attr);
int pthread_attr_destroy(pthread_attr_t *attr);
int pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate);
int pthread_attr_getdetachstate(const pthread_attr_t *attr, int *detachstate);
int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize);
int pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize);

/* Error convention: 0 on success, a positive errno value on failure. */

/* Create a thread running fn(arg) on a library-owned stack with a PROT_NONE
 * guard page. attr selects PTHREAD_CREATE_* and a stack of at least
 * PTHREAD_STACK_MIN; NULL uses PTHREAD_STACK_DEFAULT and joinable mode. */
int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);

/* Wait for a joinable thread and collect its exit status. The status travels
 * through the 32-bit exit channel, so only values that fit in int32_t
 * round-trip (pointers into mmap'd regions do not). */
int pthread_join(pthread_t thread, void **retval);

/* Terminate only the calling thread; the group stays alive. Never returns. */
void pthread_exit(void *retval) __attribute__((noreturn));

/* Route a child thread to the kernel-zombie reaper: its exit needs no join. */
int pthread_detach(pthread_t thread);

/* The calling thread's id, read from the thread control block the kernel
 * keeps at the fs base (uapi/tcb.h). Every user thread has one (the
 * always-TCB invariant), so this never fails and needs no syscall. */
pthread_t pthread_self(void);
int pthread_equal(pthread_t t1, pthread_t t2);

/* Signal masks are per-thread; pthread_kill queues on exactly `thread`. */
int pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset);
int pthread_kill(pthread_t thread, int sig);

/* ---- Mutex: one word. 0 = unlocked, 1 = locked, 2 = locked with waiters.
 * The all-zero encoding makes a zero-initialized object a valid unlocked
 * mutex. attr is ignored in this sprint. */
typedef struct
{
    volatile uint32_t state;
} pthread_mutex_t;

#define PTHREAD_MUTEX_INITIALIZER {0}

int pthread_mutex_init(pthread_mutex_t *mutex, const void *attr);
int pthread_mutex_destroy(pthread_mutex_t *mutex);
int pthread_mutex_lock(pthread_mutex_t *mutex);
/* Unlocking an idle mutex (state 0) returns -1 (EPERM) with the state
 * unchanged; a non-holder unlock of a mutex another thread holds is not
 * detectable without owner tracking and still succeeds. */
int pthread_mutex_unlock(pthread_mutex_t *mutex);
int pthread_mutex_trylock(pthread_mutex_t *mutex);

/* ---- Condvar: a sequence counter. Waiters record the counter, release the
 * mutex and futex-wait on the recorded value; every signal bumps the
 * counter, so a waiter that has not parked yet re-validates instead of
 * sleeping through it. Spurious wakeups are possible (and allowed). */
typedef struct
{
    volatile uint32_t seq;
} pthread_cond_t;

#define PTHREAD_COND_INITIALIZER {0}

int pthread_cond_init(pthread_cond_t *cond, const void *attr);
int pthread_cond_destroy(pthread_cond_t *cond);
/* Returns 0 after re-acquiring the mutex; the caller owns the predicate. */
int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);
/* Absolute CLOCK_REALTIME deadline; returns -110 (ETIMEDOUT) when it fires,
 * -28 (ENOSPC) when the kernel's fixed timed-wait table is full and the wait
 * never started. */
int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *abstime);
int pthread_cond_signal(pthread_cond_t *cond);
int pthread_cond_broadcast(pthread_cond_t *cond);

/* ---- Once: 0 = not run, 1 = initializer running, 2 = done. init runs
 * exactly once no matter how many threads race here. */
typedef volatile uint32_t pthread_once_t;

#define PTHREAD_ONCE_INIT 0

int pthread_once(pthread_once_t *once, void (*fn)(void));

/* ---- Rwlock: one word - active reader count in the low bits, writer flags
 * above. A waiting writer blocks new readers, so a reader stream cannot
 * starve it. attr is ignored in this sprint. */
typedef struct
{
    volatile uint32_t state;
} pthread_rwlock_t;

#define PTHREAD_RWLOCK_INITIALIZER {0}

int pthread_rwlock_init(pthread_rwlock_t *rwlock, const void *attr);
int pthread_rwlock_destroy(pthread_rwlock_t *rwlock);
int pthread_rwlock_rdlock(pthread_rwlock_t *rwlock);
int pthread_rwlock_wrlock(pthread_rwlock_t *rwlock);
int pthread_rwlock_unlock(pthread_rwlock_t *rwlock);
int pthread_rwlock_tryrdlock(pthread_rwlock_t *rwlock);
int pthread_rwlock_trywrlock(pthread_rwlock_t *rwlock);

#ifdef __cplusplus
}
#endif
