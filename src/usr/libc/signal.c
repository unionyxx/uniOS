#include "signal.h"

#include <errno.h>
#include <stddef.h>
#include <uapi/syscalls.h>

#include "err.h"
#include "stdio.h"
#include "syscall.h"
#include "unistd.h"

extern void __sigret(void);

_Static_assert(NSIG <= sizeof(sigset_t) * 8 + 1, "signal numbers must fit in sigset_t");

sighandler_t signal(int signum, sighandler_t handler)
{
    struct sigaction action = {0};
    struct sigaction previous = {0};
    action.sa_handler = handler;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    if (sigaction(signum, &action, &previous) != 0)
        return SIG_ERR;
    return previous.sa_handler;
}

int raise(int signum)
{
    return ret_int(
        (int64_t)syscall3(SYS_TGKILL, (uint64_t)(int64_t)getpid(), (uint64_t)(int64_t)gettid(), (uint64_t)signum));
}

int killpg(pid_t pgrp, int sig)
{
    return kill(-pgrp, sig);
}

char *strsignal(int signum)
{
    static const char *const descriptions[NSIG] = {
        [SIGHUP] = "Hangup",
        [SIGINT] = "Interrupt",
        [SIGQUIT] = "Quit",
        [SIGILL] = "Illegal instruction",
        [SIGTRAP] = "Trace/breakpoint trap",
        [SIGABRT] = "Aborted",
        [SIGBUS] = "Bus error",
        [SIGFPE] = "Floating point exception",
        [SIGKILL] = "Killed",
        [SIGUSR1] = "User defined signal 1",
        [SIGSEGV] = "Segmentation fault",
        [SIGUSR2] = "User defined signal 2",
        [SIGPIPE] = "Broken pipe",
        [SIGALRM] = "Alarm clock",
        [SIGTERM] = "Terminated",
        [SIGSTKFLT] = "Stack fault",
        [SIGCHLD] = "Child exited",
        [SIGCONT] = "Continued",
        [SIGSTOP] = "Stopped (signal)",
        [SIGTSTP] = "Stopped",
        [SIGTTIN] = "Stopped (tty input)",
        [SIGTTOU] = "Stopped (tty output)",
        [SIGURG] = "Urgent I/O condition",
        [SIGXCPU] = "CPU time limit exceeded",
        [SIGXFSZ] = "File size limit exceeded",
        [SIGVTALRM] = "Virtual timer expired",
        [SIGPROF] = "Profiling timer expired",
        [SIGWINCH] = "Window changed",
        [SIGIO] = "I/O possible",
        [SIGPWR] = "Power failure",
        [SIGSYS] = "Bad system call",
    };
    static char unknown[32];
    if (signum > 0 && signum < NSIG && descriptions[signum])
        return (char *)descriptions[signum];
    snprintf(unknown, sizeof(unknown), "Unknown signal %d", signum);
    return unknown;
}

_Noreturn void abort(void)
{
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGABRT);
    (void)sigprocmask(SIG_UNBLOCK, &blocked, NULL);
    (void)signal(SIGABRT, SIG_DFL);
    (void)raise(SIGABRT);
    (void)signal(SIGABRT, SIG_DFL);
    (void)raise(SIGABRT);
    _exit(127);
}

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

int sigsuspend(const sigset_t *mask)
{
    return ret_int((int64_t)syscall2(SYS_RT_SIGSUSPEND, (uint64_t)mask, sizeof(sigset_t)));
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
    if (!set) {
        errno = EINVAL;
        return -1;
    }
    *set = 0;
    return 0;
}

int sigfillset(sigset_t *set)
{
    if (!set) {
        errno = EINVAL;
        return -1;
    }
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
    if (!set || !valid_signal(signum)) {
        errno = EINVAL;
        return -1;
    }
    *set |= signal_bit(signum);
    return 0;
}

int sigdelset(sigset_t *set, int signum)
{
    if (!set || !valid_signal(signum)) {
        errno = EINVAL;
        return -1;
    }
    *set &= ~signal_bit(signum);
    return 0;
}

int sigismember(const sigset_t *set, int signum)
{
    if (!set || !valid_signal(signum)) {
        errno = EINVAL;
        return -1;
    }
    return (*set & signal_bit(signum)) != 0;
}
