#include "signal.h"

#include <errno.h>
#include <stddef.h>
#include <uapi/syscalls.h>

#include "err.h"
#include "syscall.h"

extern void __sigret(void);

int sigaction(int signum, const struct sigaction *act, struct sigaction *oldact)
{
    /* The kernel returns into the restorer the caller names, so the library
     * supplies its own: the handler's return lands in a sigreturn call. */
    if (act) {
        struct sigaction k_act = *act;
        k_act.sa_flags |= SA_RESTORER;
        k_act.sa_restorer = __sigret;
        const int64_t rc =
            (int64_t)syscall4(SYS_SIGACTION, (uint64_t)signum, (uint64_t)&k_act, (uint64_t)oldact, sizeof(sigset_t));
        if (rc == 0 && oldact) {
            oldact->sa_flags &= ~SA_RESTORER;
            oldact->sa_restorer = NULL;
        }
        return ret_int(rc);
    }
    return ret_int((int64_t)syscall4(SYS_SIGACTION, (uint64_t)signum, 0, (uint64_t)oldact, sizeof(sigset_t)));
}

int sigprocmask(int how, const sigset_t *set, sigset_t *oldset)
{
    return ret_int(
        (int64_t)syscall4(SYS_SIGPROCMASK, (uint64_t)how, (uint64_t)set, (uint64_t)oldset, sizeof(sigset_t)));
}

int sigpending(sigset_t *set)
{
    return ret_int((int64_t)syscall2(SYS_SIGPENDING, (uint64_t)set, sizeof(sigset_t)));
}

int sigaltstack(const stack_t *ss, stack_t *old_ss)
{
    return ret_int((int64_t)syscall2(SYS_SIGALTSTACK, (uint64_t)ss, (uint64_t)old_ss));
}

int sigemptyset(sigset_t *set)
{
    *set = 0;
    return 0;
}

int sigfillset(sigset_t *set)
{
    *set = ~(sigset_t)0;
    return 0;
}

static int valid_signal(int signum)
{
    return signum > 0 && signum < NSIG;
}

static sigset_t signal_bit(int signum)
{
    return (sigset_t)1 << (signum - 1);
}

int sigaddset(sigset_t *set, int signum)
{
    if (!valid_signal(signum)) {
        errno = EINVAL;
        return -1;
    }
    *set |= signal_bit(signum);
    return 0;
}

int sigdelset(sigset_t *set, int signum)
{
    if (!valid_signal(signum)) {
        errno = EINVAL;
        return -1;
    }
    *set &= ~signal_bit(signum);
    return 0;
}

int sigismember(const sigset_t *set, int signum)
{
    if (!valid_signal(signum)) {
        errno = EINVAL;
        return -1;
    }
    return (*set & signal_bit(signum)) != 0;
}
