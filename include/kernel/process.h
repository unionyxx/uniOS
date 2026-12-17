#pragma once
#include <kernel/event.h>
#include <kernel/mm/vma.h>
#include <kernel/sync/spinlock.h>
#include <kernel/syscall.h>
#include <stdint.h>
#include <sys/types.h>
#include <uapi/signal.h>
#include <uapi/sysinfo.h>
#include <uapi/time.h>

using ProcessState = ProcessStateU;

struct WaitQueue
{
    struct Process *head;
    struct Process *tail;
};

// Disposition of one signal. Every thread of a group carries the same
// table: sigaction writes each member's copy under the scheduler lock.
struct SignalAction
{
    uint64_t handler;  // SIG_DFL, SIG_IGN or a user address
    uint64_t flags;    // SA_*
    uint64_t mask;     // signals also blocked while the handler runs
    uint64_t restorer; // where the handler returns to (its sigreturn call)
};

// How the pending instance of a signal was raised.
struct SignalOrigin
{
    uint32_t code; // si_code
    int32_t pid;   // the sending process, or the child for SIGCHLD
    uint32_t uid;
    int32_t status; // SIGCHLD: the child's wait status
};

// Indexed by signal number, so entry 0 is unused.
struct SignalControl
{
    uint64_t pending; // pending signals, one bit each
    uint64_t blocked; // this thread's mask; SIGKILL and SIGSTOP are never in it
    SignalAction actions[NSIG];
    SignalOrigin origin[NSIG];
    // A fault raised by the instruction the thread is about to resume. It is
    // delivered before anything else pending and cannot be blocked.
    uint64_t fault_addr;
    uint32_t fault_code;
    uint8_t fault_sig; // 0 = none
    // Per-thread alternate handler stack. on_alt_stack is set only for the
    // outermost SA_ONSTACK frame and restored by its sigreturn.
    stack_t alt_stack;
    bool on_alt_stack;
};

struct Context
{
    uint64_t r15, r14, r13, r12, rbp, rbx, rip;
};

constexpr size_t FPU_STATE_SIZE = 4096; // Increased to 4K for safety

// Shared, refcounted-by-lifetime VMA list. Threads share the leader's list
// object live (the head field is shared, so unlinking the first node is
// visible to every member); fork clones the list into a fresh object (COW).
// Lifetime: the leader owns the list and frees it once no live member
// shares it (the scheduler's deferred-free rules); threads never free it.
struct VmaList
{
    VMA *head;
};

[[nodiscard]] VmaList *vma_list_alloc();
void vma_list_free(VmaList *list);

// Shared, refcounted file-descriptor table. Fork deep-copies the entries
// (per-vnode refs bumped); threads created by sys_thread_create share the
// leader's table live, so fd operations in one thread are visible to all
// siblings. The table is freed when its last holder exits.
struct FdTable
{
    alignas(64) Spinlock lock;
    uint64_t refs;
    FileDescriptor fds[MAX_OPEN_FILES];
};

// Immutable argv/environment captured by exec. Processes share this record
// across fork and thread creation; procfs reads it only while holding the
// scheduler lock, which pins both the Process and its reference.
struct ProcessExecInfo
{
    volatile uint32_t refs;
    char *cmdline;
    size_t cmdline_size;
    char *environ;
    size_t environ_size;
};

[[nodiscard]] ProcessExecInfo *process_exec_info_alloc(const char *const argv[], const char *const envp[]);
void process_exec_info_ref(ProcessExecInfo *info);
void process_exec_info_unref(ProcessExecInfo *info);

[[nodiscard]] FdTable *fd_table_alloc(bool stdio_marks = true);
[[nodiscard]] FdTable *fd_table_copy(FdTable *src);
[[nodiscard]] FdTable *fd_table_share(FdTable *t);
void fd_table_release(FdTable *t);

struct Process
{
    // === Fields accessed by assembly (PROC_* in process.asm) ===
    // MUST keep these first and carefully aligned!

    // Offset 0
    uint32_t uid;
    uint32_t _pad0;
    uint64_t _pad1;

    // Offset 16..63
    uint64_t _padding_fpu[6];

    // Offset 64 (64-byte aligned)
    uint8_t fpu_state[FPU_STATE_SIZE] __attribute__((aligned(64)));

    // Offset 64 + 4096 = 4160
    uint64_t pid;
    uint64_t parent_pid;
    char name[32];
    uint64_t cpu_time;
    uint64_t sp; // Kernel stack pointer (used in switch_to_task)

    // === Fields NOT accessed by assembly (no fixed offset required) ===

    uint64_t *stack_base;
    uint64_t stack_phys;
    uint64_t *page_table;
    ProcessState state;
    int32_t exit_status;       // wait status: (code << 8) for exit(), signum for a signal death
    uint32_t job_status;       // pending WUNTRACED/WCONTINUED status (job_change != 0)
    uint8_t job_change;        // 0 = none, CLD_STOPPED or CLD_CONTINUED
    bool group_stop_pending;   // stop requested, waiting for every member to leave its CPU
    uint8_t group_stop_signal; // stop signal to report once the whole group is parked
    uint64_t exit_value;       // the 64-bit value a thread passed to SYS_THREAD_EXIT
    uint64_t wait_for_pid;
    uint64_t wake_time;
    bool fpu_initialized;

    // The last child that exited, stamped on its parent before the kernel
    // reaper can take the zombie: `exec_done`, its wait status and, for a
    // thread, the 64-bit value it passed to SYS_THREAD_EXIT.
    bool exec_done;
    uint8_t priority;
    uint8_t _pad_priority[2];
    int32_t exec_exit_status;
    uint64_t exec_exit_value;

    FdTable *fdtab;
    ProcessExecInfo *exec_info;

    alignas(64) Spinlock vma_lock;
    VmaList *vmalist; // shared with threads, cloned on fork
    Spinlock *vma_lock_ptr;
    uint32_t _pad_vma[5]; // Maintain 64-byte alignment or at least clear padding

    uint32_t gid;  // real, effective and saved group id (one id, like uid)
    mode_t umask;  // bits cleared from the mode of every created file
    uint64_t pgid; // process group, inherited from the parent or set by setpgid
    uint64_t sid;  // session id, inherited from the parent or started by setsid
    bool execed;   // the image was replaced since the fork that made this process

    uint64_t cursor_x;
    uint64_t cursor_y;
    // Every thread of a group carries its own copy of the working directory;
    // chdir rewrites all of them, each under its own lock, so a concurrent
    // path resolution never reads a half-written directory name.
    Spinlock cwd_lock;
    char cwd[256];
    uint64_t exec_entry; // user rip and rsp a kernel-launched task starts at
    uint64_t exec_sp;

    uint32_t time_slice;
    uint64_t last_run_time;
    uint64_t block_start_time;

    // Thread-group state: leader_pid is the process's own pid for leaders
    // and plain processes, the leader's pid for threads created by
    // sys_thread_create. exit() group-kills every live member.
    uint64_t leader_pid;
    uint64_t user_stack_lo; // recorded thread stack (0 = none)
    uint64_t user_stack_size;

    // Static TLS state. fs_base is the thread pointer (UniTcb address, 0
    // until installed). The template facts are group-wide: they describe
    // the image's PT_TLS inside this address space, cloned per thread at
    // create. tls_lo/tls_len record this thread's own TLS mapping (leaders'
    // blocks die with the address space, so theirs stay 0).
    uint64_t fs_base;
    uint64_t tls_template_va;
    uint64_t tls_template_size;   // PT_TLS p_memsz; 0 = image has no TLS
    uint64_t tls_template_filesz; // PT_TLS p_filesz; file-backed prefix, tail is zero
    uint64_t tls_align;           // PT_TLS p_align; 0 = image has no TLS
    uint64_t tls_lo;              // this thread's TLS mapping (0 = none)
    uint64_t tls_len;

    bool thread_detached; // detached at exit: routes to the kernel-zombie auto-reap
    bool timed_wake;      // woken by the deadline walker (futex timeouts)

    // ITIMER_REAL, shared by every member of the thread group. Deadlines use
    // timekeeping_monotonic_ns(); zero disarms. Fork starts with no timer,
    // thread creation copies the group's current state, and exec preserves it.
    uint64_t real_timer_deadline_ns;
    uint64_t real_timer_interval_ns;

    // Permanent kernel service (e.g. UsbService): runs for the lifetime of
    // the system and never exits. The debug teardown audit exempts it from
    // the "every boot-created kernel task must exit" leak check.
    bool persistent;

    // Set while this member's group is being exec-terminated (the window
    // from exec_terminate_thread_group's first kill scan to the
    // address-space swap): sys_thread_create refuses new members of that
    // group with -11 so a late-published thread cannot outlive the scan
    // and run on the freed old address space, or wedge the exec's death
    // deadline into a spurious refusal. Guarded by g_sched_lock.
    bool exec_in_progress;

    // Physical address of the 32-bit futex word this process is parked on
    // (page + word offset). Valid only while queued on a futex bucket's
    // wait_queue: set under the bucket lock before the park, read by
    // FUTEX_WAKE's word-matched walk under the same bucket lock.
    uint64_t futex_word_phys;

    SignalControl signals;

    struct Process *children_list;
    struct Process *sibling_next;
    struct Process *next;       // Global process list
    struct Process *queue_next; // Ready/sleep/wait queue next
    WaitQueue *waiting_queue;   // Owning wait queue when blocked on a queue
    bool in_ready_queue;
    bool on_cpu;
    WaitQueue wait_queue;       // Child/other waiters blocked on this process
    WaitQueue event_wait_queue; // Waiters blocked in SYS_GET_EVENT for this process
    EventQueue event_queue;

    // Timer-sampled user/system time and waited descendants, in timer ticks.
    // Kept in the non-fixed tail so all assembly and VM offsets stay unchanged.
    uint64_t user_time;
    uint64_t system_time;
    uint64_t child_user_time;
    uint64_t child_system_time;

    uint32_t preempt_count;
    uint32_t preempt_pending;
#ifdef DEBUG
    // Trailing canary: a wild write into the struct (heap overflow from a
    // neighbour, stale-pointer reuse) corrupts this before the scheduler
    // fields that keep the process list walkable. Checked by the scheduler's
    // list-integrity guard.
    uint64_t debug_canary;
#endif
};

extern "C" void switch_to_task(Process *current, Process *next);

[[nodiscard]] Process *process_get_current();
[[nodiscard]] Process *process_find_by_pid(uint64_t pid);
[[nodiscard]] uint64_t process_fork(struct SyscallFrame *frame);
void process_init();
// Exit with a wait status of `code << 8`, ending the whole thread group.
void process_exit(int32_t code);
// Die from a default-fatal signal: the wait status is the signal number.
[[noreturn]] void process_exit_from_signal(int sig);
[[nodiscard]] int64_t process_waitpid(int64_t pid, int32_t *status, int options);
// Aggregate the calling thread group's CPU time and its waited descendants.
void process_fill_times(struct tms *out);
// Same wait, additionally returning a thread's 64-bit exit value.
[[nodiscard]] int64_t process_waitpid_value(int64_t pid, int32_t *status, int options, uint64_t *value);

// SIGKILL every live member of the caller's thread group (caller excluded,
// zombies skipped). Wakes blocked members through the signal path; called by
// process_exit before the caller zombifies.
void process_group_kill_siblings(Process *self);

// Terminate only the calling thread: unmap the recorded user stack while on
// the kernel stack, then exit without group-kill. Never returns.
[[noreturn]] void sys_thread_exit(int64_t status);

// Mark a child thread detached (ESRH/-10 if not a live child): it leaves the
// caller's children list and the kernel-zombie reaper takes it on exit.
int64_t sys_thread_detach(uint64_t tid);

// Change the working directory of the caller's whole thread group.
int process_set_cwd(Process *self, const char *path);

// ---- Process groups and sessions -------------------------------------------------
// Every thread of a group carries the group's pgid and sid. A fork inherits
// both; setsid starts a session and setpgid moves the caller or a child of
// it that has not exec'd yet into a group of the caller's session.

// pid 0 names the caller; pgid 0 names the target itself. 0, or -errno.
[[nodiscard]] int64_t process_setpgid(uint64_t pid, uint64_t pgid);
// pid 0 names the caller. The group id, or -ESRCH.
[[nodiscard]] int64_t process_getpgid(uint64_t pid);
// pid 0 names the caller. The session id, or -ESRCH (-EPERM for another session).
[[nodiscard]] int64_t process_getsid(uint64_t pid);
// Makes the caller session and group leader, unless it already leads a
// group. The new session id, or -EPERM.
[[nodiscard]] int64_t process_setsid(void);

// Wait for a joinable thread created by the caller and collect its 64-bit
// exit value. Returns 0, or -errno (-ECHILD when tid is not a joinable child
// of this process, -EINTR when a signal interrupts the wait).
int64_t sys_thread_join(uint64_t tid, uint64_t *value_ptr);

void system_reboot();
void system_poweroff();
