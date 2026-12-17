#pragma once

#include <uapi/signal.h>

#ifdef __cplusplus
extern "C" {
#endif

int kill(pid_t pid, int sig);
int killpg(pid_t pgrp, int sig);
sighandler_t signal(int signum, sighandler_t handler);
int raise(int signum);
char *strsignal(int signum);
int sigaction(int signum, const struct sigaction *act, struct sigaction *oldact);
int sigprocmask(int how, const sigset_t *set, sigset_t *oldset);
int sigsuspend(const sigset_t *mask);
int sigpending(sigset_t *set);
int sigaltstack(const stack_t *ss, stack_t *old_ss);

int sigemptyset(sigset_t *set);
int sigfillset(sigset_t *set);
int sigaddset(sigset_t *set, int signum);
int sigdelset(sigset_t *set, int signum);
int sigismember(const sigset_t *set, int signum);

#ifdef __cplusplus
}
#endif
