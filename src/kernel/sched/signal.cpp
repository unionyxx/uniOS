// Signal generation and delivery.
//
// A generated signal sets its bit in a thread's pending set, with one record
// of how it was raised: standard signals merge, so two pending SIGTERMs are
// one signal. Signals sent to a process (kill, SIGCHLD, timers) are queued on
// the thread group's leader; signals a thread raised itself (tgkill, a fault,
// SIGPIPE from its own write) on that thread.
//
// A signal is delivered where its thread returns to user mode, on that
// thread, so delivery takes no lock: only the thread clears its pending bits,
// and senders only set them. A handler runs on a frame built on the thread's
// own stack: the return address, then the ucontext it resumes to, then the
// siginfo, then the floating point state. The return address is the restorer,
// whose sigreturn call restores the ucontext.
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/user_ptr.h>
#include <libk/kstring.h>
#include <uapi/errno.h>
#include <uapi/syscalls.h>

extern "C" void init_fpu_state(uint8_t *fpu_buffer);
extern "C" void save_fpu_state(uint8_t *fpu_buffer);
extern "C" uint8_t g_use_xsave;
extern "C" uint32_t g_xsave_mask_lo;
extern "C" uint32_t g_xsave_mask_hi;
extern "C" uint32_t g_xsave_area_size;

namespace {

constexpr uint64_t kUnmaskable = (1ULL << SIGKILL) | (1ULL << SIGSTOP);
constexpr uint64_t kAllSignals = (1ULL << NSIG) - 1;
// SIG_DFL and SIG_IGN as stored in a disposition.
constexpr uint64_t kSigDefault = 0;
constexpr uint64_t kSigIgnore = 1;

constexpr uint64_t kFlagTf = 1ULL << 8;
constexpr uint64_t kFlagIf = 1ULL << 9;
constexpr uint64_t kFlagDf = 1ULL << 10;
// RFLAGS bits a restored context may set: the status flags, the trap flag,
// the direction flag and alignment check.
constexpr uint64_t kUserFlags = 0xCD5ULL | (1ULL << 18);

constexpr uint64_t kUserCS = 0x23;
constexpr uint64_t kUserSS = 0x1B;

// A return to user mode that does not follow a syscall.
constexpr int64_t kNotSyscall = -1;

// What a process does with a signal it has no handler for.
enum class SigDefault : uint8_t
{
    Terminate,
    Core,
    Ignore,
    Stop,
    Continue
};

constexpr SigDefault kDefaultAction[NSIG] = {
    SigDefault::Ignore,    SigDefault::Terminate, SigDefault::Terminate, SigDefault::Core,      SigDefault::Core,
    SigDefault::Core,      SigDefault::Core,      SigDefault::Core,      SigDefault::Core,      SigDefault::Terminate,
    SigDefault::Terminate, SigDefault::Core,      SigDefault::Terminate, SigDefault::Terminate, SigDefault::Terminate,
    SigDefault::Terminate, SigDefault::Terminate, SigDefault::Ignore,    SigDefault::Continue,  SigDefault::Stop,
    SigDefault::Stop,      SigDefault::Stop,      SigDefault::Stop,      SigDefault::Ignore,    SigDefault::Core,
    SigDefault::Core,      SigDefault::Terminate, SigDefault::Terminate, SigDefault::Ignore,    SigDefault::Terminate,
    SigDefault::Terminate, SigDefault::Core,
};

// The part of a handler's frame at fixed offsets from the stack pointer the
// handler is entered with. The floating point state follows, 64-byte aligned.
struct RtSigFrame
{
    uint64_t pretcode; // the restorer: where the handler returns
    ucontext_t uc;     // what it returns to
    siginfo_t info;    // its second argument under SA_SIGINFO
};

// A signal taken from the pending state, with what siginfo reports of it.
struct SignalTaken
{
    int sig;
    uint32_t code;
    int32_t pid;
    uint32_t uid;
    int32_t status;
    uint64_t addr;
};

[[nodiscard]] bool has_handler(const SignalAction &act)
{
    return act.handler > kSigIgnore;
}

// Bytes of floating point state a signal frame carries.
[[nodiscard]] size_t fpu_state_size()
{
    if (!g_use_xsave)
        return 512; // fxsave writes the legacy area only
    // xsave adds a 64-byte header, then each enabled extension. The size is
    // architectural; the bound keeps a broken one off the kernel stack.
    if (g_xsave_area_size < 576 || g_xsave_area_size > FPU_STATE_SIZE)
        return 576;
    return g_xsave_area_size;
}

// The state comes back from user memory: a reserved bit in MXCSR or a
// feature bit the CPU does not have would fault xrstor in the kernel.
void restore_fpu_state(const uint8_t *fpu_buffer)
{
    alignas(64) uint8_t sanitized[FPU_STATE_SIZE];
    kstring::memcpy(sanitized, fpu_buffer, FPU_STATE_SIZE);

    uint32_t *mxcsr = reinterpret_cast<uint32_t *>(&sanitized[24]);
    *mxcsr &= 0xFFBF;

    if (g_use_xsave) {
        const uint64_t xcr0 = (static_cast<uint64_t>(g_xsave_mask_hi) << 32) | g_xsave_mask_lo;
        uint64_t *xstate_bv = reinterpret_cast<uint64_t *>(&sanitized[512]);
        *xstate_bv &= xcr0;
        kstring::zero_memory(&sanitized[520], 56);
        const uint32_t lo = g_xsave_mask_lo;
        const uint32_t hi = g_xsave_mask_hi;
        asm volatile("xrstor %0" ::"m"(*sanitized), "a"(lo), "d"(hi) : "memory");
    } else {
        asm volatile("fxrstor64 %0" ::"m"(*sanitized) : "memory");
    }
}

// Calls that report EINTR even to an SA_RESTART handler. Their whole job is
// the wait, so a caller told about a signal must be able to see that; and a
// sigreturn is not a call the restored context returns from.
[[nodiscard]] bool syscall_restartable(int64_t nr)
{
    switch (nr) {
        case kNotSyscall:
        case SYS_SIGRETURN:
        case SYS_POLL:
        case SYS_EPOLL_WAIT:
        case SYS_NANOSLEEP:
        case SYS_PAUSE:
            return false;
        default:
            return true;
    }
}

// Takes the next signal the thread must act on, lowest number first, and
// clears it from the pending state. A fault goes first and ignores the mask:
// it was raised by the very instruction the thread is about to resume.
bool take_signal(Process *p, SignalTaken *out)
{
    if (p->signals.fault_sig != 0) {
        out->sig = p->signals.fault_sig;
        out->code = p->signals.fault_code;
        out->pid = 0;
        out->uid = 0;
        out->status = 0;
        out->addr = p->signals.fault_addr;
        p->signals.fault_sig = 0;
        return true;
    }

    const uint64_t deliverable = __atomic_load_n(&p->signals.pending, __ATOMIC_ACQUIRE) & ~p->signals.blocked;
    for (int sig = 1; sig < NSIG; sig++) {
        const uint64_t bit = 1ULL << sig;
        if ((deliverable & bit) == 0)
            continue;
        __sync_fetch_and_and(&p->signals.pending, ~bit);
        const SignalOrigin &origin = p->signals.origin[sig];
        out->sig = sig;
        out->code = origin.code;
        out->pid = origin.pid;
        out->uid = origin.uid;
        out->status = origin.status;
        out->addr = 0;
        return true;
    }
    return false;
}

void save_mcontext(const InterruptFrame *regs, uint64_t oldmask, uint64_t fault_addr, uint64_t fpstate, mcontext_t *mc)
{
    greg_t *g = mc->gregs;
    g[REG_R8] = static_cast<greg_t>(regs->r8);
    g[REG_R9] = static_cast<greg_t>(regs->r9);
    g[REG_R10] = static_cast<greg_t>(regs->r10);
    g[REG_R11] = static_cast<greg_t>(regs->r11);
    g[REG_R12] = static_cast<greg_t>(regs->r12);
    g[REG_R13] = static_cast<greg_t>(regs->r13);
    g[REG_R14] = static_cast<greg_t>(regs->r14);
    g[REG_R15] = static_cast<greg_t>(regs->r15);
    g[REG_RDI] = static_cast<greg_t>(regs->rdi);
    g[REG_RSI] = static_cast<greg_t>(regs->rsi);
    g[REG_RBP] = static_cast<greg_t>(regs->rbp);
    g[REG_RBX] = static_cast<greg_t>(regs->rbx);
    g[REG_RDX] = static_cast<greg_t>(regs->rdx);
    g[REG_RAX] = static_cast<greg_t>(regs->rax);
    g[REG_RCX] = static_cast<greg_t>(regs->rcx);
    g[REG_RSP] = static_cast<greg_t>(regs->rsp);
    g[REG_RIP] = static_cast<greg_t>(regs->rip);
    g[REG_EFL] = static_cast<greg_t>(regs->rflags);
    g[REG_CSGSFS] = static_cast<greg_t>(regs->cs);
    g[REG_ERR] = static_cast<greg_t>(regs->err_code);
    // -1 marks a context interrupted by a syscall rather than by a trap.
    g[REG_TRAPNO] = static_cast<greg_t>(regs->int_no);
    g[REG_OLDMASK] = static_cast<greg_t>(oldmask >> 1);
    g[REG_CR2] = static_cast<greg_t>(fault_addr);
    mc->fpregs = reinterpret_cast<fpregset_t>(fpstate);
    kstring::zero_memory(mc->reserved1, sizeof(mc->reserved1));
}

// Writes a dispositions table entry to every thread of the caller's group.
void set_action_group(Process *self, int sig, const SignalAction &action)
{
    const uint64_t flags = scheduler_big_lock_irqsave();
    Process *scan = scheduler_get_process_list();
    if (scan) {
        do {
            if (scan->leader_pid == self->leader_pid)
                scan->signals.actions[sig] = action;
            scan = scan->next;
        } while (scan != scheduler_get_process_list());
    }
    scheduler_big_unlock_irqrestore(flags);
}

// Builds the frame a handler returns through on the thread's own stack and
// points `regs` at the handler's entry. Returns false when the stack cannot
// hold the frame.
bool setup_handler(Process *p, InterruptFrame *regs, const SignalTaken &taken, const SignalAction &act,
                   int64_t syscall_num)
{
    // What the handler returns to. A syscall that gave up with EINTR has done
    // nothing, so with SA_RESTART it is rewound to its instruction and runs
    // again after the handler.
    InterruptFrame saved = *regs;
    if (syscall_restartable(syscall_num) && (act.flags & SA_RESTART) && static_cast<int64_t>(saved.rax) == -EINTR) {
        saved.rip -= 2;
        saved.rax = static_cast<uint64_t>(syscall_num);
    }

    const uint64_t blocked = p->signals.blocked;
    uint64_t mask = blocked | act.mask;
    if (!(act.flags & SA_NODEFER))
        mask |= 1ULL << taken.sig;
    mask &= ~kUnmaskable;

    // Below the red zone, with the return address at 8 mod 16 as after a
    // call, so the ucontext is 16-byte aligned. An SA_ONSTACK disposition
    // switches only the outermost handler; nested handlers keep the live rsp.
    const stack_t &alt = p->signals.alt_stack;
    const bool use_alt = (act.flags & SA_ONSTACK) != 0 && !p->signals.on_alt_stack && alt.ss_sp != nullptr &&
                         alt.ss_size >= MINSIGSTKSZ && (alt.ss_flags & SS_DISABLE) == 0;
    const uint64_t stack_low = use_alt ? reinterpret_cast<uint64_t>(alt.ss_sp) : 0;
    const uint64_t stack_top = use_alt ? stack_low + alt.ss_size : regs->rsp;
    const uint64_t red_zone = use_alt ? 0 : 128;
    if (stack_top < red_zone)
        return false;
    const size_t fp_size = fpu_state_size();
    const uint64_t needed = sizeof(RtSigFrame) + 63 + fp_size;
    const uint64_t limit = stack_top - red_zone;
    if (limit < needed + 16)
        return false;
    const uint64_t sp = ((limit - needed - 16) & ~15ULL) + 8;
    const uint64_t fpstate = (sp + sizeof(RtSigFrame) + 63) & ~63ULL;
    if (sp < stack_low || fpstate < stack_low || fpstate + fp_size > stack_top)
        return false;
    if (!validate_user_ptr(reinterpret_cast<void *>(sp), fpstate + fp_size - sp, true))
        return false;

    // The frame carries what sigreturn puts back: the registers as they
    // were, and the mask from before the handler.
    RtSigFrame frame{};
    frame.pretcode = act.restorer;
    frame.uc.uc_flags = (g_use_xsave ? UC_FP_XSTATE : 0) | (use_alt ? UC_ALT_ENTER : 0);
    frame.uc.uc_stack = alt;
    frame.uc.uc_stack.ss_flags =
        static_cast<int>((alt.ss_flags & SS_DISABLE) | (p->signals.on_alt_stack ? SS_ONSTACK : 0));
    frame.uc.uc_sigmask = static_cast<sigset_t>(blocked >> 1);
    save_mcontext(&saved, blocked, taken.addr, fpstate, &frame.uc.uc_mcontext);

    siginfo_t &info = frame.info;
    info.si_signo = taken.sig;
    info.si_code = static_cast<int>(taken.code);
    info.si_pid = taken.pid;
    info.si_uid = taken.uid;
    info.si_status = taken.status;
    // The payload is a union: clearing si_addr here would also erase the
    // sender's pid and uid for kill/tgkill. A zero fault address is already
    // covered by the zero-initialized frame.
    if (taken.addr)
        info.si_addr = reinterpret_cast<void *>(taken.addr);

    // Use the thread's aligned FPU slot as the bounce instead of putting a
    // 4 KiB array on the exception stack. Saving the live state here is also
    // exactly what the next context switch would record in this slot.
    save_fpu_state(p->fpu_state);

    KSTAC();
    const bool copied = safe_copy_to_user(reinterpret_cast<void *>(sp), &frame, sizeof(frame)) &&
                        safe_copy_to_user(reinterpret_cast<void *>(fpstate), p->fpu_state, fp_size);
    KCLAC();
    if (!copied)
        return false;
    if (use_alt)
        p->signals.on_alt_stack = true;

    regs->rip = act.handler;
    regs->rsp = sp;
    regs->rdi = static_cast<uint64_t>(taken.sig);
    regs->rsi = (act.flags & SA_SIGINFO) ? sp + offsetof(RtSigFrame, info) : 0;
    regs->rdx = sp + offsetof(RtSigFrame, uc);
    regs->rax = 0;
    regs->rcx = 0;
    regs->r8 = 0;
    regs->r9 = 0;
    regs->r10 = 0;
    regs->r11 = 0;
    // A handler is a C function: it starts with the direction flag clear.
    regs->rflags &= ~(kFlagDf | kFlagTf);

    p->signals.blocked = mask;
    if (act.flags & SA_RESETHAND)
        set_action_group(p, taken.sig, SignalAction{});
    return true;
}

// Delivers every signal the thread can take, then leaves `regs` ready to
// return to user mode: at the entry of a handler for the first signal that
// has one, after the default action for the rest. One handler per return;
// the others follow its sigreturn.
void deliver(Process *p, InterruptFrame *regs, int64_t syscall_num, bool allow_stop_schedule)
{
    while (true) {
        SignalTaken taken{};
        if (!take_signal(p, &taken))
            break;

        const SignalAction act = p->signals.actions[taken.sig];
        if (has_handler(act)) {
            if (!setup_handler(p, regs, taken, act, syscall_num))
                process_exit_from_signal(SIGSEGV);
            return;
        }

        switch (kDefaultAction[taken.sig]) {
            case SigDefault::Ignore:
            case SigDefault::Continue:
                continue;
            case SigDefault::Stop:
                process_stop_current_group(taken.sig, allow_stop_schedule);
                if (!allow_stop_schedule)
                    return;
                continue;
            case SigDefault::Terminate:
            case SigDefault::Core:
                process_exit_from_signal(taken.sig);
        }
    }

    // No handler ran, so nothing in user mode has seen the interruption: a
    // syscall that gave up with EINTR picks up where it left off.
    if (syscall_restartable(syscall_num) && static_cast<int64_t>(regs->rax) == -EINTR) {
        regs->rip -= 2;
        regs->rax = static_cast<uint64_t>(syscall_num);
    }
}

void to_interrupt_frame(const SyscallFrame *src, InterruptFrame *dst)
{
    dst->r15 = src->r15;
    dst->r14 = src->r14;
    dst->r13 = src->r13;
    dst->r12 = src->r12;
    dst->r11 = src->rflags; // what the syscall instruction left in rcx and r11
    dst->r10 = src->arg4;
    dst->r9 = src->arg6;
    dst->r8 = src->arg5;
    dst->rbp = src->rbp;
    dst->rdi = src->rdi;
    dst->rsi = src->rsi;
    dst->rdx = src->rdx;
    dst->rcx = src->rip;
    dst->rbx = src->rbx;
    dst->rax = src->rax;
    dst->int_no = static_cast<uint64_t>(kNotSyscall);
    dst->err_code = 0;
    dst->rip = src->rip;
    dst->cs = src->cs;
    dst->rflags = src->rflags;
    dst->rsp = src->rsp;
    dst->ss = src->ss;
}

void to_syscall_frame(const InterruptFrame *src, SyscallFrame *dst)
{
    dst->r15 = src->r15;
    dst->r14 = src->r14;
    dst->r13 = src->r13;
    dst->r12 = src->r12;
    dst->rbp = src->rbp;
    dst->rbx = src->rbx;
    dst->arg4 = src->r10;
    dst->arg5 = src->r8;
    dst->arg6 = src->r9;
    dst->rdi = src->rdi;
    dst->rsi = src->rsi;
    dst->rdx = src->rdx;
    dst->rax = src->rax;
    dst->rip = src->rip;
    dst->rflags = src->rflags;
    dst->rsp = src->rsp;
}

// True when a return to user mode has signal work to do.
bool work_pending(const Process *p)
{
    return p->signals.fault_sig != 0 ||
           (__atomic_load_n(&p->signals.pending, __ATOMIC_ACQUIRE) & ~p->signals.blocked) != 0;
}

[[nodiscard]] bool ignored(const SignalControl &signals, int sig)
{
    const uint64_t handler = signals.actions[sig].handler;
    return handler == kSigIgnore || (handler == kSigDefault && kDefaultAction[sig] == SigDefault::Ignore);
}

} // namespace

// ---- generation --------------------------------------------------------------

void signal_raise_fault(Process *p, int sig, uint32_t code, uint64_t addr)
{
    if (!p || sig <= 0 || sig >= NSIG)
        return;
    p->signals.fault_addr = addr;
    p->signals.fault_code = code;
    p->signals.fault_sig = static_cast<uint8_t>(sig);
}

static void signal_send_with_code_locked(Process *p, int sig, const Process *sender, int32_t status, int32_t code)
{
    if (!p || sig <= 0 || sig >= NSIG)
        return;
    if (sig == SIGCONT)
        process_continue_group_locked(p);
    if (ignored(p->signals, sig))
        return;

    const bool stop = sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
    if (stop) {
        Process *scan = scheduler_get_process_list();
        if (scan) {
            do {
                if (scan->leader_pid == p->leader_pid)
                    __sync_fetch_and_and(&scan->signals.pending, ~(1ULL << SIGCONT));
                scan = scan->next;
            } while (scan != scheduler_get_process_list());
        }
    }

    SignalOrigin &origin = p->signals.origin[sig];
    origin.code = code;
    origin.pid = sender ? static_cast<int32_t>(sender->pid) : 0;
    origin.uid = sender ? sender->uid : 0;
    origin.status = status;
    __sync_or_and_fetch(&p->signals.pending, 1ULL << sig);
    if (sig == SIGKILL)
        scheduler_wake_stopped_group_locked(p);
    scheduler_wake_for_signal_locked(p);
}

void signal_send_from_locked(Process *p, int sig, const Process *sender, int32_t status)
{
    signal_send_with_code_locked(p, sig, sender, status, sender ? SI_USER : SI_KERNEL);
}

void signal_send_locked(Process *p, int sig)
{
    signal_send_from_locked(p, sig, nullptr, 0);
}

void signal_send(Process *p, int sig)
{
    // The big lock irqsave: the PS/2 IRQ path reaches this through
    // signal_send_current, and the big lock is always the outermost lock.
    const uint64_t flags = scheduler_big_lock_irqsave();
    signal_send_locked(p, sig);
    scheduler_big_unlock_irqrestore(flags);
    // A cross-core wake needs the resched IPI to reach parked idle cores this
    // tick instead of the next (a no-op on one core).
    scheduler_notify_idle_cpus();
}

extern "C" void signal_send_current(int sig)
{
    signal_send(process_get_current(), sig);
}

Process *signal_group_target_locked(uint64_t leader_pid, int sig)
{
    Process *leader = nullptr;
    Process *eligible = nullptr;
    Process *fallback = nullptr;
    Process *scan = scheduler_get_process_list();
    if (!scan)
        return nullptr;
    const uint64_t bit = 1ULL << sig;
    do {
        if (scan->leader_pid == leader_pid && scan->state != ProcessState_Zombie) {
            if (scan->pid == leader_pid)
                leader = scan;
            else if (!fallback)
                fallback = scan;
            if (!eligible && (__atomic_load_n(&scan->signals.blocked, __ATOMIC_ACQUIRE) & bit) == 0)
                eligible = scan;
        }
        scan = scan->next;
    } while (scan != scheduler_get_process_list());

    if (leader && (__atomic_load_n(&leader->signals.blocked, __ATOMIC_ACQUIRE) & bit) == 0)
        return leader;
    if (eligible)
        return eligible;
    return leader ? leader : fallback;
}

void signal_notify_child_exit(Process *parent, const Process *child)
{
    if (!parent || !child)
        return;

    int code = CLD_EXITED;
    const int termsig = child->exit_status & 0x7F;
    if (termsig != 0)
        code = (termsig < NSIG && kDefaultAction[termsig] == SigDefault::Core) ? CLD_DUMPED : CLD_KILLED;
    signal_send_with_code_locked(signal_group_target_locked(parent->leader_pid, SIGCHLD), SIGCHLD, child,
                                 child->exit_status, code);
}

void signal_notify_child_change(Process *parent, const Process *child, int stop_sig, bool continued)
{
    if (!parent || !child)
        return;
    if (!continued && (parent->signals.actions[SIGCHLD].flags & SA_NOCLDSTOP) != 0)
        return;
    const int32_t status = continued ? 0xFFFF : static_cast<int32_t>((stop_sig << 8) | 0x7F);
    signal_send_with_code_locked(signal_group_target_locked(parent->leader_pid, SIGCHLD), SIGCHLD, child, status,
                                 continued ? CLD_CONTINUED : CLD_STOPPED);
}

bool signal_explicitly_ignored(const Process *p, int sig)
{
    return p && sig > 0 && sig < NSIG && p->signals.actions[sig].handler == kSigIgnore;
}

void signal_inherit(Process *child, const Process *parent, bool forked)
{
    SignalControl &signals = child->signals;
    signals = parent->signals;
    signals.pending = 0;
    signals.fault_sig = 0;
    kstring::zero_memory(signals.origin, sizeof(signals.origin));
    // Fork copies the image, so its caught dispositions remain valid. Exec,
    // not fork, resets those handlers. A new thread has its own stack and must
    // opt in to an alternate signal stack explicitly.
    if (!forked) {
        signals.alt_stack = {};
        signals.alt_stack.ss_flags = SS_DISABLE;
        signals.on_alt_stack = false;
    }
}

void signal_reset_for_exec(Process *p)
{
    SignalControl &signals = p->signals;
    signals.pending = 0;
    signals.fault_sig = 0;
    // POSIX exec: a caught signal returns to its default action, an ignored
    // one stays ignored.
    for (int sig = 1; sig < NSIG; sig++) {
        if (has_handler(signals.actions[sig]))
            signals.actions[sig] = SignalAction{};
    }
}

[[nodiscard]] int64_t sys_kill(int64_t pid, int sig)
{
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;

    Process *current = process_get_current();
    if (!current)
        return -EPERM;

    bool found = false;   // some process matched the selector
    bool allowed = false; // ...that the caller may signal
    // Find-and-deliver under the scheduler lock: an unlocked
    // process_find_by_pid() could hand back a Process that another core reaps
    // and frees (or reuses for a different process) before the signal lands.
    const uint64_t sched_flags = scheduler_big_lock_irqsave();
    Process *scan = scheduler_get_process_list();
    if (scan) {
        const uint64_t group = pid < -1 ? static_cast<uint64_t>(-(pid + 1)) + 1 : 0;
        do {
            Process *target = scan;
            scan = scan->next;
            // The kernel task is never signalled.
            if (target->pid == 0)
                continue;

            bool selected = false;
            if (pid > 0)
                selected = target->pid == static_cast<uint64_t>(pid);
            else if (pid == 0)
                selected = target->pgid == current->pgid;
            else if (pid == -1)
                selected = target->pid != 1 && target != current;
            else
                selected = target->pgid == group;
            if (!selected)
                continue;

            found = true;
            if (current->uid != 0 && current->uid != target->uid)
                continue;
            allowed = true;
            // A signal sent to a process belongs to its whole thread group,
            // however many members the selector also matched: the group
            // takes it from one queue, and sending twice is sending once.
            if (sig != 0)
                signal_send_from_locked(signal_group_target_locked(target->leader_pid, sig), sig, current, 0);
        } while (scan != scheduler_get_process_list());
    }
    scheduler_big_unlock_irqrestore(sched_flags);
    if (sig != 0 && allowed)
        scheduler_notify_idle_cpus();

    if (!found)
        return -ESRCH;
    return allowed ? 0 : -EPERM;
}

[[nodiscard]] int64_t sys_tgkill(int64_t tgid, int64_t tid, int sig)
{
    if (tgid <= 0 || tid <= 0 || sig < 0 || sig >= NSIG)
        return -EINVAL;

    Process *current = process_get_current();
    if (!current)
        return -EPERM;

    const uint64_t sched_flags = scheduler_big_lock_irqsave();
    Process *target = nullptr;
    Process *scan = scheduler_get_process_list();
    if (scan) {
        do {
            if (scan->pid == static_cast<uint64_t>(tid) && scan->leader_pid == static_cast<uint64_t>(tgid)) {
                target = scan;
                break;
            }
            scan = scan->next;
        } while (scan != scheduler_get_process_list());
    }
    if (!target) {
        scheduler_big_unlock_irqrestore(sched_flags);
        return -ESRCH;
    }
    if (current->uid != 0 && current->uid != target->uid) {
        scheduler_big_unlock_irqrestore(sched_flags);
        return -EPERM;
    }
    if (sig != 0)
        signal_send_with_code_locked(target, sig, current, 0, SI_TKILL);
    scheduler_big_unlock_irqrestore(sched_flags);
    if (sig != 0)
        scheduler_notify_idle_cpus();
    return 0;
}

[[nodiscard]] int64_t sys_rt_sigprocmask(int how, const sigset_t *set, sigset_t *oldset, size_t sigsetsize)
{
    if (sigsetsize != sizeof(sigset_t))
        return -EINVAL;
    Process *p = process_get_current();
    if (!p)
        return -EPERM;

    uint64_t next = __atomic_load_n(&p->signals.blocked, __ATOMIC_ACQUIRE);
    if (set) {
        if (how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK)
            return -EINVAL;
        if (!validate_user_ptr(set, sizeof(*set), false))
            return -EFAULT;
        sigset_t in = 0;
        KSTAC();
        const bool copied = safe_copy_from_user(&in, set, sizeof(in));
        KCLAC();
        if (!copied)
            return -EFAULT;

        const uint64_t bits = (static_cast<uint64_t>(in) << 1) & kAllSignals;
        if (how == SIG_BLOCK)
            next |= bits;
        else if (how == SIG_UNBLOCK)
            next &= ~bits;
        else
            next = bits;
        next &= ~kUnmaskable;
    }

    if (oldset) {
        if (!validate_user_ptr(oldset, sizeof(*oldset), true))
            return -EFAULT;
        const sigset_t old = static_cast<sigset_t>(__atomic_load_n(&p->signals.blocked, __ATOMIC_ACQUIRE) >> 1);
        KSTAC();
        const bool copied = safe_copy_to_user(oldset, &old, sizeof(old));
        KCLAC();
        if (!copied)
            return -EFAULT;
    }
    if (set)
        __atomic_store_n(&p->signals.blocked, next, __ATOMIC_RELEASE);
    return 0;
}

[[nodiscard]] int64_t sys_rt_sigsuspend(const sigset_t *set, size_t sigsetsize)
{
    if (sigsetsize != sizeof(sigset_t))
        return -EINVAL;
    Process *p = process_get_current();
    if (!p)
        return -EPERM;
    if (!validate_user_ptr(set, sizeof(*set), false))
        return -EFAULT;
    sigset_t requested = 0;
    KSTAC();
    const bool copied = safe_copy_from_user(&requested, set, sizeof(requested));
    KCLAC();
    if (!copied)
        return -EFAULT;

    const uint64_t previous = __atomic_load_n(&p->signals.blocked, __ATOMIC_ACQUIRE);
    const uint64_t temporary = ((static_cast<uint64_t>(requested) << 1) & kAllSignals) & ~kUnmaskable;
    __atomic_store_n(&p->signals.blocked, temporary, __ATOMIC_RELEASE);
    while (!scheduler_signal_pending(p))
        scheduler_sleep_ms(1000);
    __atomic_store_n(&p->signals.blocked, previous, __ATOMIC_RELEASE);
    return -EINTR;
}

[[nodiscard]] int64_t sys_rt_sigpending(sigset_t *set, size_t sigsetsize)
{
    if (sigsetsize != sizeof(sigset_t))
        return -EINVAL;
    Process *p = process_get_current();
    if (!p)
        return -EPERM;
    if (!validate_user_ptr(set, sizeof(*set), true))
        return -EFAULT;

    const sigset_t pending = static_cast<sigset_t>(__atomic_load_n(&p->signals.pending, __ATOMIC_ACQUIRE) >> 1);
    KSTAC();
    const bool copied = safe_copy_to_user(set, &pending, sizeof(pending));
    KCLAC();
    return copied ? 0 : -EFAULT;
}

// ---- dispositions ------------------------------------------------------------

[[nodiscard]] int64_t sys_sigaltstack(const stack_t *ss, stack_t *old_ss)
{
    Process *p = process_get_current();
    if (!p)
        return -EPERM;

    if (old_ss) {
        stack_t out = p->signals.alt_stack;
        const bool disabled = (out.ss_flags & SS_DISABLE) != 0 || out.ss_sp == nullptr || out.ss_size == 0;
        out.ss_flags = static_cast<int>((disabled ? SS_DISABLE : 0) | (p->signals.on_alt_stack ? SS_ONSTACK : 0));
        if (!validate_user_ptr(old_ss, sizeof(*old_ss), true))
            return -EFAULT;
        KSTAC();
        const bool copied = safe_copy_to_user(old_ss, &out, sizeof(out));
        KCLAC();
        if (!copied)
            return -EFAULT;
    }
    if (!ss)
        return 0;
    if (p->signals.on_alt_stack)
        return -EPERM;
    if (!validate_user_ptr(ss, sizeof(*ss), false))
        return -EFAULT;
    stack_t next{};
    KSTAC();
    const bool copied = safe_copy_from_user(&next, ss, sizeof(next));
    KCLAC();
    if (!copied)
        return -EFAULT;
    if (next.ss_flags != 0 && next.ss_flags != SS_DISABLE)
        return -EINVAL;
    if (next.ss_flags == SS_DISABLE) {
        p->signals.alt_stack = {};
        p->signals.alt_stack.ss_flags = SS_DISABLE;
        return 0;
    }
    if (next.ss_size < MINSIGSTKSZ)
        return -EINVAL;
    const uint64_t base = reinterpret_cast<uint64_t>(next.ss_sp);
    if (base == 0 || base > USER_SPACE_MAX || next.ss_size > USER_SPACE_MAX - base)
        return -EFAULT;
    if (!validate_user_ptr(next.ss_sp, next.ss_size, true))
        return -EFAULT;
    next.ss_flags = 0;
    p->signals.alt_stack = next;
    return 0;
}

[[nodiscard]] int64_t sys_rt_sigaction(int sig, const struct sigaction *act, struct sigaction *oldact,
                                       size_t sigsetsize)
{
    if (sigsetsize != sizeof(sigset_t))
        return -EINVAL;
    if (sig <= 0 || sig >= NSIG)
        return -EINVAL;
    Process *p = process_get_current();
    if (!p)
        return -EPERM;

    const SignalAction current = p->signals.actions[sig];
    if (oldact) {
        struct sigaction out{};
        out.sa_handler = reinterpret_cast<sighandler_t>(current.handler);
        out.sa_mask = static_cast<sigset_t>(current.mask >> 1);
        out.sa_flags = current.flags & ~SA_RESTORER;
        out.sa_restorer = nullptr;
        if (!validate_user_ptr(oldact, sizeof(*oldact), true))
            return -EFAULT;
        KSTAC();
        const bool copied = safe_copy_to_user(oldact, &out, sizeof(out));
        KCLAC();
        if (!copied)
            return -EFAULT;
    }
    if (!act)
        return 0;
    // SIGKILL and SIGSTOP can be asked about, never caught or ignored:
    // allowing a handler would let a process make itself unkillable.
    if (sig == SIGKILL || sig == SIGSTOP)
        return -EINVAL;
    if (!validate_user_ptr(act, sizeof(*act), false))
        return -EFAULT;
    struct sigaction in{};
    KSTAC();
    const bool copied = safe_copy_from_user(&in, act, sizeof(in));
    KCLAC();
    if (!copied)
        return -EFAULT;

    SignalAction next{};
    next.handler = reinterpret_cast<uint64_t>(in.sa_handler);
    if (next.handler != kSigDefault && next.handler != kSigIgnore) {
        // The handler address is loaded into RIP by an iretq on the kernel
        // stack, which faults unrecoverably outside user memory.
        if (next.handler >= USER_SPACE_MAX)
            return -EFAULT;
        // The handler returns into the restorer, whose sigreturn restores the
        // interrupted context: x86-64 has the caller supply it.
        if (!(in.sa_flags & SA_RESTORER) || !in.sa_restorer)
            return -EINVAL;
        next.restorer = reinterpret_cast<uint64_t>(in.sa_restorer);
    }
    next.flags = in.sa_flags;
    next.mask = (static_cast<uint64_t>(in.sa_mask) << 1) & kAllSignals & ~kUnmaskable;
    set_action_group(p, sig, next);
    return 0;
}

// ---- delivery ----------------------------------------------------------------

extern "C" void signal_check(uint64_t syscall_num, SyscallFrame *frame)
{
    Process *p = process_get_current();
    if (!work_pending(p))
        return;
    // After a sigreturn the frame is the restored context, not the result of
    // a call an interruption could rewind.
    const int64_t returning_from = syscall_num == SYS_SIGRETURN ? kNotSyscall : static_cast<int64_t>(syscall_num);

    InterruptFrame regs{};
    to_interrupt_frame(frame, &regs);
    deliver(p, &regs, returning_from, true);
    to_syscall_frame(&regs, frame);
}

extern "C" void signal_check_interrupt(InterruptFrame *frame)
{
    if ((frame->cs & 3) != 3)
        return;
    Process *p = process_get_current();
    if (work_pending(p))
        deliver(p, frame, kNotSyscall, frame->int_no != 14);
}

// A sigreturn the thread cannot be trusted with ends it, like any other
// SIGSEGV it cannot handle better.
[[noreturn]] static void bad_sigreturn()
{
    process_exit_from_signal(SIGSEGV);
}

[[nodiscard]] int64_t sys_rt_sigreturn(SyscallFrame *frame)
{
    Process *p = process_get_current();

    // The restorer is entered by the handler's return, which pops the frame's
    // first word: the stack pointer names the ucontext that follows it.
    const uint64_t uc_addr = frame->rsp;
    if (!validate_user_ptr(reinterpret_cast<void *>(uc_addr), sizeof(ucontext_t), false))
        bad_sigreturn();

    ucontext_t uc{};
    KSTAC();
    bool copied = safe_copy_from_user(&uc, reinterpret_cast<void *>(uc_addr), sizeof(uc));
    KCLAC();
    if (!copied)
        bad_sigreturn();

    alignas(64) uint8_t fp[FPU_STATE_SIZE];
    if (uc.uc_mcontext.fpregs != nullptr) {
        const size_t fp_size = fpu_state_size();
        if (!validate_user_ptr(uc.uc_mcontext.fpregs, fp_size, false))
            bad_sigreturn();
        kstring::zero_memory(fp, sizeof(fp));
        KSTAC();
        copied = safe_copy_from_user(fp, uc.uc_mcontext.fpregs, fp_size);
        KCLAC();
        if (!copied)
            bad_sigreturn();
    } else {
        init_fpu_state(fp); // no saved state: the default
    }
    restore_fpu_state(fp);

    const greg_t *g = uc.uc_mcontext.gregs;
    // The context is user memory: execution resumes in user space only, or
    // the iretq that returns to it would fault in ring 0.
    const uint64_t rip = static_cast<uint64_t>(g[REG_RIP]);
    if (rip >= USER_SPACE_MAX)
        bad_sigreturn();
    const uint64_t rflags = (static_cast<uint64_t>(g[REG_EFL]) & kUserFlags) | kFlagIf | 2;

    frame->r15 = static_cast<uint64_t>(g[REG_R15]);
    frame->r14 = static_cast<uint64_t>(g[REG_R14]);
    frame->r13 = static_cast<uint64_t>(g[REG_R13]);
    frame->r12 = static_cast<uint64_t>(g[REG_R12]);
    frame->rbp = static_cast<uint64_t>(g[REG_RBP]);
    frame->rbx = static_cast<uint64_t>(g[REG_RBX]);
    frame->arg4 = static_cast<uint64_t>(g[REG_R10]);
    frame->arg5 = static_cast<uint64_t>(g[REG_R8]);
    frame->arg6 = static_cast<uint64_t>(g[REG_R9]);
    frame->rdi = static_cast<uint64_t>(g[REG_RDI]);
    frame->rsi = static_cast<uint64_t>(g[REG_RSI]);
    frame->rdx = static_cast<uint64_t>(g[REG_RDX]);
    frame->rax = static_cast<uint64_t>(g[REG_RAX]);
    frame->rip = rip;
    frame->cs = kUserCS;
    frame->rflags = rflags;
    frame->rsp = static_cast<uint64_t>(g[REG_RSP]);
    frame->ss = kUserSS;

    p->signals.blocked = ((static_cast<uint64_t>(uc.uc_sigmask) << 1) & kAllSignals) & ~kUnmaskable;
    if ((uc.uc_flags & UC_ALT_ENTER) != 0)
        p->signals.on_alt_stack = false;
    // The entry path stores a call's result in the frame's rax: for this one
    // call the result is the restored rax.
    return g[REG_RAX];
}

// ---- what blocking loops ask -------------------------------------------------

bool signal_default_fatal(int sig)
{
    return kDefaultAction[sig] == SigDefault::Terminate || kDefaultAction[sig] == SigDefault::Core;
}

bool scheduler_fatal_signal_pending(const Process *p)
{
    if (!p)
        return false;
    const uint64_t deliverable = __atomic_load_n(&p->signals.pending, __ATOMIC_ACQUIRE) & ~p->signals.blocked;
    for (int sig = 1; sig < NSIG; sig++) {
        if ((deliverable & (1ULL << sig)) && !has_handler(p->signals.actions[sig]) && signal_default_fatal(sig))
            return true;
    }
    return false;
}

bool scheduler_signal_pending(const Process *p)
{
    if (!p)
        return false;
    return p->signals.fault_sig != 0 ||
           (__atomic_load_n(&p->signals.pending, __ATOMIC_ACQUIRE) & ~p->signals.blocked) != 0;
}
