#pragma once
#include <kernel/panic.h>
#include <stddef.h>
#include <stdint.h>
#include <uapi/signal.h>

struct Process;
struct SyscallFrame;

// ---- generation --------------------------------------------------------------
// A generated signal sets its bit in a thread's pending set. An ignored
// signal (SIG_IGN, or the default action where that is to ignore) is dropped
// when generated. `locked` variants run under the scheduler lock, which the
// caller holds across a find-and-act.

// Record a synchronous CPU fault on the current thread. Fault delivery goes
// before ordinary pending signals and cannot be blocked, because the faulting
// instruction cannot make forward progress until it is resolved.
void signal_raise_fault(Process *p, int sig, uint32_t code, uint64_t addr);

// Queue `sig` for thread `p`, waking it if it is blocked.
void signal_send(Process *p, int sig);
void signal_send_locked(Process *p, int sig);
// Same, recording who sent it, and the wait status for SIGCHLD.
void signal_send_from_locked(Process *p, int sig, const Process *sender, int32_t status);
extern "C" void signal_send_current(int sig);

// The thread that takes a signal sent to the thread group `leader_pid`: the
// leader when it can take it, otherwise a live member that does not block it.
// If every member blocks it, it stays queued on the leader (or the first live
// member after the leader's exit). Caller holds the scheduler lock. Null when
// the group has no live member.
Process *signal_group_target_locked(uint64_t leader_pid, int sig);

// Report a child's final thread-group exit to its parent. The child is the
// group leader, so siginfo carries its pid, uid, and final wait status.
// Caller holds the scheduler lock.
void signal_notify_child_exit(Process *parent, const Process *child);
// Report a stop or continue transition with the child's wait status.
void signal_notify_child_change(Process *parent, const Process *child, int stop_sig, bool continued);

// A new thread starts with its creator's dispositions and mask. A forked
// child keeps both ignored and caught dispositions.
void signal_inherit(Process *child, const Process *parent, bool forked);
// True only for an explicit SIG_IGN, not a default-ignore action. Callers use
// this for SIGCHLD's special auto-reap rule while holding the scheduler lock.
bool signal_explicitly_ignored(const Process *p, int sig);
// The image is being replaced: caught dispositions return to the default.
// The mask and pending signals carry over.
void signal_reset_for_exec(Process *p);

// kill(2): a positive pid names a process, 0 the caller's process group, -1
// every process the caller may signal, a negative pid the group -pid.
[[nodiscard]] int64_t sys_kill(int64_t pid, int sig);
// tgkill(2): signal one thread in the named thread group, with SI_TKILL.
[[nodiscard]] int64_t sys_tgkill(int64_t tgid, int64_t tid, int sig);
// rt_sigprocmask(2) and rt_sigpending(2). `sigsetsize` must be sizeof(sigset_t).
[[nodiscard]] int64_t sys_rt_sigprocmask(int how, const sigset_t *set, sigset_t *oldset, size_t sigsetsize);
[[nodiscard]] int64_t sys_rt_sigpending(sigset_t *set, size_t sigsetsize);
// Atomically replace the mask and sleep until a signal becomes pending.
[[nodiscard]] int64_t sys_rt_sigsuspend(const sigset_t *set, size_t sigsetsize);
// sigaltstack(2): per-thread alternate handler stack.
[[nodiscard]] int64_t sys_sigaltstack(const stack_t *ss, stack_t *old_ss);
// rt_sigaction(2). `sigsetsize` must be sizeof(sigset_t).
[[nodiscard]] int64_t sys_rt_sigaction(int sig, const struct sigaction *act, struct sigaction *oldact,
                                       size_t sigsetsize);
// rt_sigreturn(2): restores the context a handler's frame saved.
[[nodiscard]] int64_t sys_rt_sigreturn(SyscallFrame *frame);

// ---- delivery ----------------------------------------------------------------
// Delivery happens where a thread returns to user mode, on the thread itself.
// signal_check runs after a syscall (syscall_num names the call, or is
// SYS_SIGRETURN when the frame was just restored by one) and
// signal_check_interrupt before an interrupt return to user mode.
extern "C" void signal_check(uint64_t syscall_num, SyscallFrame *frame);
extern "C" void signal_check_interrupt(InterruptFrame *frame);

// True when the signal's default disposition terminates the process.
bool signal_default_fatal(int sig);
// True when a pending signal would take its default-fatal action; blocking
// loops use this to bail out with -EINTR instead of sleeping through kill.
bool scheduler_fatal_signal_pending(const Process *p);
// True when any signal this thread can take is pending. Blocking I/O loops
// use this to return -EINTR so the return-to-user path can run an installed
// handler (the shell's SIGINT) instead of sleeping through it.
bool scheduler_signal_pending(const Process *p);
