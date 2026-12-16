# Processes

Userspace programs are ELF binaries loaded from the VFS. Process state lives in `struct Process` (`include/kernel/process.h`), whose first fields have assembly-fixed offsets (static-asserted against the context-switch and usermode assembly).

## Process Model

- Kernel stack: 64 KiB of contiguous frames; the first eight qwords are `0xDEADBEEFDEADBEEF` canaries checked on every schedule.
- FPU state: a 4 KiB xsave area embedded in the struct.
- Per-process: a refcounted `FdTable` (128 slots, shared live by threads, deep-copied by fork), VMA list guarded by a VMA lock, cwd (256 bytes), signal state, 128-slot event queue, children/sibling/global linkage.
- States: Ready, Running, Blocked, Sleeping, Zombie, Waiting.
- Threads (`SYS_THREAD_CREATE`) are processes with their own pids; see [Threads](#threads).

## Fork

`SYS_FORK` clones the current process:

1. FPU state and fd table are copied (vnode refcounts bumped under the fd lock).
2. The address space is cloned under the parent's VMA lock: the kernel half is shared, the user half is deep-copied with frame refcount bumps, and writable non-shared pages are write-protected in **both** parent and child (copy-on-write). Shared pages keep their write permission.
3. A full-range TLB shootdown publishes the CoW downgrade.
4. VMAs are cloned, the child gets a fresh kernel stack seeded with a `SyscallFrame` that returns 0 in `rax`.
5. TLS carries over: `fs_base` and the group template facts are copied unchanged (the CoW clone keeps the same VAs, so the inherited thread pointer stays valid) while the thread-owned mapping range stays 0 — the child is a new leader. The TCB page is broken private for the child and its `tid` rewritten to the child's pid (a plain CoW copy would leave the parent's); the TLS block below it stays COW-shared, so `__thread` values survive fork.

The child's pid is captured before it is published to the scheduler — a fast exit on another core could otherwise free the struct before fork returns.

## Exec

`SYS_EXEC` replaces the process image:

- A threaded process tears its thread group down first, mirroring exit-group: every live member is SIGKILLed through the locked signal path, the deaths are awaited (bounded at 1 s, yielding so members run to their deaths), and the joinable zombies are reaped so the deferred-free paths own their stacks and structs. A member that wedges past the deadline makes the exec fail — the address space must stay untouched while a sibling still runs on it. From the first kill scan to the swap, the exec'ing member carries `exec_in_progress`: `SYS_THREAD_CREATE` refuses new members of that group with `-11` (EAGAIN), so a thread published after the scan cannot outlive it and run on the freed old address space, or wedge the death deadline into a spurious exec refusal. The address-space swap then clears the survivor's pending signals: the killed members' exit cascade group-signals their survivors, and a pending SIGKILL from that cascade would otherwise be delivered to the fresh image at the syscall trampoline, killing it before its first instruction. Signals sent after the swap target the new image.
- The ELF is validated (`\x7FELF`, ELF64, little-endian, `ET_EXEC`/`ET_DYN`, `EM_X86_64`, sane program headers). Entry must be covered by a segment, and overlapping `PT_LOAD` segments are rejected (they could merge writable and executable ranges).
- Segments map with `USER` plus `WRITABLE` when `PF_W` and `NX` unless `PF_X`; the 32 KiB user stack maps below `0x0000700000000000`. Each page's BSS tail (`[filesz, memsz)`) is zeroed with the range clamped to the page — the lower bound is `max(page start, vaddr+filesz)`, because on pages deep in a multi-page BSS the file end lies below the page and an unclamped subtraction would wrap the zero-fill into unrelated physical memory below the segment.
- A `PT_TLS` header, when present, is validated like a loadable segment (file bytes inside the image, `filesz <= memsz`, template confined to the user half — a kernel-half `p_vaddr` is rejected because it becomes the clone source for later thread creates), and the image's TLS facts (`tls_template_va`/`tls_template_size`/`tls_template_filesz`/`tls_align`) are recorded for the thread group.
- The new image's TLS block and TCB are installed in the loader's fresh address space **before** the point of no return — an allocation failure fails the exec cleanly, with nothing swapped. A *present but malformed* `PT_TLS` fails the exec the same way, with a serial line naming the offending field (`p_filesz` over `p_memsz`, template bytes outside the image, a vaddr leaving the user half, a non-power-of-two `p_align`); an image with no `PT_TLS` installs the TCB-only mapping. The TCB `tid` is the exec'ing pid (exec preserves it, and the loader is a byte copy of the live process); the exec'ing thread's own thread-owned mapping went with the old space.
- The old address space and VMAs are freed only after the new ones are installed; CR3 is switched on return to user. The new `fs_base` and template facts are swapped in the same critical section as the page tables, and the thread pointer is written into FS immediately after the swap — the syscall return path bypasses the context-switch choke point that normally arms it.

There is no argv/envp or aux vector: `crt0` calls `main()` with no arguments.

## Threads

`sys_thread_create` (`src/kernel/sched/scheduler.cpp`) allocates a `Process` that shares the creator's address space — page table, VMA list, and VMA lock (the leader's embedded lock through `vma_lock_ptr`) — and the fd table **live** (`fd_table_share` bumps the table's refcount; open/close in one thread is immediately visible to siblings, while fork deep-copies). It gets a private kernel stack, its own pid, and `leader_pid` = the creator's leader pid; plain processes lead their own group.

- The entry frame is cloned from the caller's live syscall frame, so the thread starts with the caller's user segments and rflags; `arg` reaches the entry in `rdi` through the `thread_ret` trampoline.
- The thread's own TLS mapping is installed next: the caller's TLS template is read out of the caller's space with `safe_copy_from_user` into a bounce buffer, then mapped as a fresh block + TCB whose `tid` is the new pid. Only the file-backed `p_filesz` prefix crosses the user boundary — the `.tbss` tail's VAs are never read (they alias the following `.bss`; see [Userspace — Thread-Local Storage](userspace.md#thread-local-storage)) and are zeroed in the bounce like the exec path's copy. A failed template read fails the create with `-14` (EFAULT) after full unwind; a failed mapping with `-12` (ENOMEM). A create refused by the exec-teardown gate drains the just-installed TLS mapping before returning `-11` (EAGAIN). See [Thread-Local Storage](#thread-local-storage).
- `SYS_GETPID` in a thread returns the thread's own pid. A joinable thread is a child of its **creator** only: `SYS_WAIT4` reaps it from the creating thread, not from the group.
- Detached threads (the `THREAD_DETACHED` create flag or `SYS_THREAD_DETACH`) are orphaned to pid 0 — the kernel-zombie reaper collects them with no waitpid, and a later waitpid on the tid fails. `SYS_THREAD_DETACH` refuses forked children (`-10` ECHILD): they lead their own group, and orphaning them would discard their exit status.
- The fd table outlives any single thread: each exit drops one reference (`process_release_private_fds`), and the table — with its vnodes — is freed only at the last release.

## Thread-Local Storage

Each user thread owns one anonymous RW mapping holding its static TLS block and TCB, installed by `tls_install` (`src/kernel/sched/tls.cpp`): first-fit from the same floor as anonymous `SYS_MMAP`, address selection + VMA publication + PTE installation under one VMA-lock hold, pages zero-filled and the template/TCB written through the direct map.

- Layout: the TLS block (`PT_TLS` `p_memsz` bytes at `p_memsz` rounded up to `p_align` — exactly the linker's `TPOFF` rounding — below the thread pointer), the zero alignment gap directly below the TCB when `p_memsz` is not a multiple of `p_align`, and the 16-byte `UniTcb` above it. The thread pointer (`fs_base`) is the TCB address; `fs:0` holds the TCB's own address, `fs:8` the thread's pid. See [Userspace — Thread-Local Storage](userspace.md#thread-local-storage).
- Always-TCB invariant: an image with no `PT_TLS` (memsz 0) still gets a TCB-only mapping, so `fs:0` is valid for every user thread — `pthread_self` has no fallback path.
- Lifecycle: exec and the boot launcher (`kernel_exec`) install the leader's block (the launcher's throwaway loader has pid 0, so the TCB `tid` is patched to the child's pid through the direct map before the task is queued); `sys_thread_create` clones the caller's template facts into a fresh block for the new thread; `sys_thread_exit` unmaps the range along with the stack; fork inherits the COW'd block and rewrites the child's `tid`. Every member carries the template facts, so a thread created by a thread clones the image template like the leader does.
- The scheduler writes the target's `fs_base` at its single dispatch choke point on every context switch, a thread's first run included (`cpu_set_user_fs_base`: `wrfsbase` when FSGSBASE is advertised, else the FS_BASE MSR). Kernel tasks carry `fs_base` 0, which clears a stale user FS when a core parks on idle. `enter_user_mode` deliberately loads no FS selector — a selector load rewrites the hidden descriptor base and would wipe the armed thread pointer, while a null FS selector with a non-zero base addresses fine in long mode.

## Exit and Wait

`process_exit(status)` — the `SYS_EXIT` and fatal-signal path — first kills the thread group: every other live process with the same `leader_pid` is sent SIGKILL under the scheduler lock (blocked waiters are woken; zombies are skipped). Then:

1. Releases private fds (detached under the fd lock, vnode refs dropped outside it) and shared-memory references.
2. Under the scheduler lock: becomes a Zombie with an exit status; orphans are reparented to pid 1 (or to the pid-0 kernel task when init is absent); waiters are woken.
3. Switches to the kernel address space **before** scheduling, so the exiting core never runs on the dying task's mappings.

`sys_thread_exit(status)` (`SYS_THREAD_EXIT`) runs the same common path minus the group kill, after unmapping the thread's recorded stack range and TLS mapping, each strictly while on the kernel stack (a refused unmap leaks the mapping and logs at error level). The exit status travels through the `int32_t` channel — fatal-signal deaths carry `-signum`, and `pthread_join` collects only values that fit. Shm mappings (the WM registry, window buffers) and the kernel sound stream belong to the *group's* shared address space, not to the member: a member-only exit keeps every one of them mapped; only the exit that ends the group — any `exit()`, or the last live member's `sys_thread_exit` — unmaps the shm regions and stops the sound stream the group owned. The decision runs under the scheduler lock before the member is marked zombie, so concurrent sibling exits resolve it exactly once (the theoretical last-two-pure-pthread-exits-in-the-same-instant window leaks the shm blocks; it never crashes).

`SYS_WAIT4` supports specific pids, any-child (`-1`), `WNOHANG`, `WUNTRACED`, and `WCONTINUED`. Stop and continue events return the child pid with `(signal << 8) | 0x7f` or `0xffff` without reaping it; zombie reaping still frees the kernel stack, address space, and VMAs — except when the page table, VMA list, or vma lock is still shared with live threads; such zombies are parked on a deferred-free list (a debug-maintained list length is read by the boot teardown audit) and retried on every reap pass. A waitpid that finds the child in its children list but not in the global process list refuses the reap (the entry was already detached) instead of freeing a possibly deferred or dangling struct. Kernel-parented zombies are reaped automatically.

## Signals

The 31 standard signals are defined in `include/uapi/signal.h`, with the usual dispositions: `SIG_DFL`, `SIG_IGN`, or a handler. Each signal's default action is to terminate, to terminate with a core dump, to ignore, to stop, or to continue.

State and generation (`src/kernel/sched/signal.cpp`):

- A thread carries a pending set, a blocked mask, the disposition table and, per signal, a record of how it was raised. Standard signals merge: two pending `SIGTERM`s are one. A signal whose disposition ignores it is dropped when raised. `SYS_SIGPROCMASK` (`rt_sigprocmask`; arg4 is `sizeof(sigset_t)`) changes only the calling thread's mask with `SIG_BLOCK`, `SIG_UNBLOCK`, or `SIG_SETMASK`; `SIGKILL` and `SIGSTOP` cannot be blocked. `SYS_SIGPENDING` (`rt_sigpending`; arg2 is `sizeof(sigset_t)`) returns the calling thread's full pending set, including blocked signals. User `sigset_t` uses bit `sig - 1`; the kernel masks use bit `sig`.
- Signals sent to a process prefer the leader when it does not block the signal, otherwise a live member that can take it; if all members block it, it stays queued on the leader (or the first live member after the leader exits). `SYS_KILL` finds the target under the scheduler lock (lookup-while-reap safe) and checks uid (root, self, or same uid). Signal 0 is an existence check.
- `SYS_TGKILL` (`tgkill`) instead queues on exactly the requested TID in the named thread group and records `SI_TKILL`; `kill` records `SI_USER`. `si_addr` is written only for faults because it shares siginfo's union storage with the sender's pid and uid.
- The last live member of a child's thread group sends `SIGCHLD` to the parent with the group leader's pid and uid, the final wait status, and `CLD_EXITED`, `CLD_KILLED`, or `CLD_DUMPED`. An earlier `pthread_exit` does not report a process death. `SA_NOCLDSTOP` suppresses only the stop notification, not the `WUNTRACED` event or continued/exit notifications. `SA_NOCLDWAIT` suppresses `SIGCHLD`, detaches the exited group from its parents' child lists, and hands its zombies to the existing kernel auto-reaper so later waits report `ECHILD` instead of leaking.
- The scheduler big lock is held around set-pending and wake, so a sender can never lose the wake of a target that is between its condition check and its wait-queue push.
- `ITIMER_REAL` uses the monotonic clock and expires from the scheduler's existing wake pass, without helper tasks. Every member shares the group's deadline and interval; fork disarms the child, exec preserves the timer, and expiry sends one process-directed `SIGALRM` before rearming a periodic timer. `ITIMER_VIRTUAL` and `ITIMER_PROF` report `ENOSYS`.
- Every thread of a group carries the same dispositions. `SYS_SIGACTION` (`rt_sigaction`; arg4 is `sizeof(sigset_t)`) writes each member's copy under the scheduler lock. It refuses `SIGKILL` and `SIGSTOP`, a handler outside user memory, and a handler without the `SA_RESTORER` address it returns into. A forked child keeps ignored dispositions and loses caught ones, and so does an exec; a new thread inherits its creator's table and mask.

Delivery:

- A signal is delivered where its thread returns to ring 3, after a syscall or after an interrupt, on that thread. The thread alone clears its pending bits, so delivery takes no lock. The lowest-numbered deliverable signal goes first and one handler runs per return; the rest follow its `sigreturn`.
- A handler runs on a frame built on the thread's own stack, below the red zone: the restorer address, then a `ucontext_t` (the machine context, the mask from before the handler and a pointer to the floating point state), then the `siginfo_t`, then the state itself. The handler is called with the signal number, and under `SA_SIGINFO` with the addresses of the `siginfo_t` and the `ucontext_t`. It runs with the direction flag clear.
- `sa_mask` and, unless `SA_NODEFER` is set, the signal itself are blocked while the handler runs. `SA_RESETHAND` returns the disposition to the default after one run.
- `SYS_SIGRETURN` (`rt_sigreturn`) is what the restorer calls, with the stack pointer on the `ucontext_t`. It resumes only in user memory, forces user CS and SS, keeps only the status, trap, direction and alignment-check flags, and restores the floating point state with masked MXCSR and xstate bits. Its result is the restored `rax`, because the syscall entry path stores every call's result there. libc installs `__sigret` as the restorer.
- A blocking call interrupted by a signal returns `-EINTR`. With `SA_RESTART`, or when no handler ran, a restartable call is rewound to its `syscall` instruction and runs again after the handler. `poll`, `epoll_wait` and `sigreturn` always report `EINTR`.
- A signal with a default action of terminate or core dump ends the whole thread group; the wait status is the signal number. Default-stop delivery removes the whole group from scheduling and reports `CLD_STOPPED`; `SIGCONT` resumes it from the generation path and reports `CLD_CONTINUED`. Stop and continue discard each other's pending signals. A stop taken on the page-fault IST is recorded and requeued for a normal return path, because switching there would let another task overwrite the IST's saved frame.

Synchronous CPU exceptions use the same return-to-user path instead of terminating unconditionally in the exception handler. A page fault records `SIGSEGV` with `SEGV_MAPERR` or `SEGV_ACCERR` and CR2, invalid opcode records `SIGILL`/`ILL_ILLOPC`, divide error records `SIGFPE`/`FPE_INTDIV`, alignment check records `SIGBUS`/`BUS_ADRALN`, and breakpoint/debug traps record `SIGTRAP`. The saved context identifies the faulting instruction; a handler may repair the mapping or change that context and return through `sigreturn`. Faults go before ordinary pending signals and cannot be masked. Double fault and machine check remain unrecoverable. The handler's FPU copy uses the thread's own aligned `fpu_state` slot, not a 4 KiB temporary on the page-fault IST stack.

Blocking kernel paths (stdin, pipes, sockets, `waitpid`, event waits) return `-EINTR` when a signal the thread can take is pending. Futex waits do so when a default-fatal one is.

## PTYs and controlling terminals

Devfs mounts `/dev` and `/dev/pts`. Opening `/dev/ptmx` allocates one of 16 fixed PTY slots and returns its master; `TIOCGPTN` reports the slot id, `TIOCSPTLCK` unlocks the slave, and `/dev/pts/<id>` or `TIOCGPTPEER` opens it. Each direction has a 16 KiB queue. Fixed slots mean no per-open heap ownership or slot-recycle races: a slot returns only after both ends are closed.

The line discipline supports canonical and raw input, `ICRNL`/`INLCR`/`IGNCR`/`ISTRIP`, `OPOST`/`ONLCR`, erase/kill/EOF, echo, `IXON` output stop/start, and `ISIG` foreground `SIGINT`/`SIGQUIT`/`SIGTSTP`. Signal characters flush both queues unless `NOFLSH` is set. Canonical delimiters are appended and echoed only after queue capacity is known, so a blocked retry cannot duplicate them; a full 4096-byte line still receives its delimiter. Reads and writes block with `EINTR`, support `O_NONBLOCK`, and share the pipe/epoll wait generation. A slave drains queued input before EOF after master close; a master reports hangup and `EIO` after the last slave close. Closing the master also sends `SIGHUP` to the foreground group. `TCGETS`/`TCSETS*`, window size, foreground pgid, `TIOCSCTTY`, and `TIOCGSID` are implemented. Only a slave may acquire the controlling terminal, a session may have one controlling PTY, and the foreground process group must belong to that session. `/dev/tty` opens the session's controlling PTY, while `setsid` plus `TIOCSCTTY` establishes it. Raw `VMIN` and `VTIME` are implemented, including timed first-byte reads, partial reads after the inter-byte timeout, and minimum-byte blocking; canonical mode ignores them. Alternate signal stacks remain future work. Stop/continue and controlling-terminal foreground process groups use the job-control implementation above. Contiguous slave output is pushed in spans so large writes do not wake pollers once per byte.

## UID Model

`SYS_GETUID`/`SYS_SETUID` manage a per-process uid (root can set). The kernel parses `/etc/passwd` and `/etc/shadow` (`src/kernel/core/kuser.cpp`) and persists them to `/data/etc/` when they change. VFS permission checks are uid-only (owner bits, else other bits; uid 0 bypasses).
