# Scheduling

The scheduler (`src/kernel/sched/scheduler.cpp`) is a preemptive, priority-based scheduler with a single global runqueue model and per-core execution state.

## Runqueues and Priorities

- Three priority levels (0 = highest). Ready queues are singly-linked FIFOs through `Process::queue_next`; pops scan priority 0 first.
- Time slices: priority 0 gets 5 ticks, priority 1 gets 20, priority 2 gets 50 (tick = 1 ms at the 1000 Hz timer).
- A task that exhausts its slice is demoted one level (max 2) and its slice resets. Waking from sleep boosts priority one level.
- Interactive boost: the window manager and the focused window's process are held at priority 0.
- Big lock: `g_sched_lock` guards runqueues, the sleep queue, wait queues, and the process list. It is always taken with interrupts disabled. Leaf locks (PMM, heap, VMA, fd, pipe, futex, epoll) may nest under it but may only re-enter the scheduler through `scheduler_wait(queue, &leaf)`, which releases the leaf lock before switching. After a context switch, the scheduler lock is released on the target task's behalf. `scheduler_sleep()` also releases it explicitly when an already-pending signal skips the context-switch path.

## Preemption and Ticks

The timer interrupt fires on vector 32 (see Timers below). The handler calls `timer_handler()`, which returns the number of scheduler jiffies this interrupt represents, sends EOI, then either records a pending preemption (`preempt_count > 0`) or calls `scheduler_schedule_elapsed(jiffies)`. On the BSP one interrupt is one jiffy (1 ms); on APs the timer fires slower, so one interrupt accounts for the AP divisor's worth of jiffies at once. `preempt_disable/enable` bracket critical kernel sections; SMP bring-up uses them to wait with ticks advancing but no scheduling.

Every `scheduler_schedule()` checks the current task's kernel stack canaries (the first eight qwords must remain `0xDEADBEEFDEADBEEF`) and panics on overflow.

## Task Creation

`scheduler_create_task` allocates a 64-byte-aligned `Process`, a 16-page kernel stack from contiguous PMM frames, canary words, and an initial context. Creation and publication are split (`scheduler_create_task_deferred` + `scheduler_enqueue_task`) so a task is fully initialized before any core can pick it up — an ordering requirement for cross-core pickup. Boot uses this for the `DeferredInit` and `InitLaunch` tasks.

Each core has a private idle task (pid 0) that is never inserted into the runqueue. When nothing is runnable, the core parks in `sti; hlt`. A RESCHED IPI (`scheduler_notify_idle_cpus`) wakes idle cores whenever work becomes ready; it is sent on every enqueue, wake, and input notification.

## Sleep and Wait Queues

- The sleep queue is delta-encoded: each entry stores ticks relative to the previous entry, and each tick consumes elapsed time from the head.
- Wait queues are FIFOs. `scheduler_wait(queue, lock)` pushes the task, releases the given lock, schedules, and re-acquires the lock on return. `scheduler_wake_all` additionally nudges the global epoll wait queue; `scheduler_wake_one` wakes exactly the head waiter (wake-one + resleep-on-miss).
- A task joining a wait queue is marked off-CPU at push time (`wait_queue_push` clears `on_cpu`) even though it still executes until the context switch inside the scheduler call. This matters because wakes can run between the push and the switch — including the sleeper's own `scheduler_schedule_internal` (the epoll deadline check lives there): with `on_cpu` still set, the wake flipped the task to Ready while `ready_queue_push` skipped it (on-CPU guard) and the scheduler skipped its own re-queue (state no longer Running), leaving the task in no queue at all — lost forever, which froze all of user space minutes after boot.
- Blocking paths (stdin reads, pipes, futex, event waits) return `-EINTR` when a fatal signal becomes pending.
- Wait queues carry no native timeout: a timed futex wait (`sys_futex` with a nonzero `timeout_ms`) or a timed `sys_epoll_wait` registers the waiter in a dynamic timed-wait registry (hash table keyed by process, grown on load), and the scheduler tick path wakes entries whose deadline passed, keeping the earliest deadline armed in a global. Entries whose waiter has not parked yet are kept and re-checked on later ticks, so arming before the queue push cannot lose the timeout. A registration is dropped when the wait ends first by wake, signal, expiry, or process exit; an entry allocation failure fails the wait with `-ENOMEM` instead of silently waiting forever — there is no fixed capacity.

## Context Switch

The switch path compares the next task's page table against the CR3 actually loaded on this core (`PerCpu.current_cr3_phys`) — not against the previous task's — because `process_exit()` switches to kernel page tables before scheduling while a runnable sibling thread may share the dying task's page table. It then updates the TSS rsp0 and calls the assembly switch (`src/arch/x86_64/boot/process.asm`), which saves callee-saved registers, the kernel stack pointer, and the FPU state (4 KiB xsave area at a fixed offset in `Process`).

## Timekeeping

`src/kernel/time/timekeeping.cpp` provides `timekeeping_monotonic_ns()`: one ordered TSC read (RDTSCP when present, else LFENCE+RDTSC) plus per-CPU offset and scale. Tiers, feature-detected at init: invariant+TSC_ADJUST-synced TSC (offsets from TSC_ADJUST deltas), invariant-but-unsynced TSC (offsets sandwiched against the ACPI PM timer each tick), or tick-derived fallback when the TSC is unusable. `timekeeping_monotonic_ns_clamped(last)` exists for migration-safe reads (phase 3 wiring). The jiffy tick remains the scheduler's clock in this phase.

## Timers and Time

- Primary tick: LAPIC timer in periodic mode, calibrated once on the BSP against a PIT channel 2 one-shot 10 ms window (divide-by-16). The BSP runs it at 1000 Hz; APs program the calibrated count multiplied by the AP divisor (10), so they take scheduling interrupts at 100 Hz and report 10 jiffies per interrupt. Newly-ready work still reaches idle cores promptly through the RESCHED IPI.
- Only the BSP increments the global tick counter; AP LAPIC timers service local scheduling interrupts only. The BSP is therefore the source of the scheduler clock.
- Fallback: without an APIC, PIT channel 0 at the requested rate via PIC IRQ0.
- TSC timebase: at boot the kernel calibrates the TSC against a 50 ms PIT channel 2 window (ACPI PM timer fallback) and exposes `timer_tsc_freq_hz()`, `timer_now_us()` (microsecond monotonic clock), and `udelay()` (busy delay). `SYS_GET_TSC_FREQ` returns the calibrated frequency in MHz (0 when calibration failed); consumers fall back to the tick clock.
- `timer_poll_wait_ms` busy-waits using PIT channel 2 one-shots in <= 50 ms chunks (used by pid-0 contexts and SMP bring-up delays).
- Uptime syscalls derive from ticks; wall-clock time comes from the CMOS RTC (BCD/binary and 12/24-hour handling, double-read reconciliation, fallback date when no RTC is detected). See `src/drivers/rtc/rtc.cpp`.

## Shutdown

`system_reboot` / `system_poweroff` serialize on a single initiator, sync the filesystems, stop the other CPUs with the STOP IPI (see [SMP](smp.md)), disable interrupts on the initiating CPU, then leave scheduler operation permanently. They do not mark live processes as zombies: sync can schedule and perform device I/O, so normal wait/reap paths must never see a still-running or queued task as dead. No userspace teardown is needed because neither operation resumes normal execution.

- Reboot: `wbinvd`, ACPI reset register, keyboard controller `0x64/0xFE`, PCI reset `0xCF9`, and finally a triple fault.
- Poweroff: ACPI PM1a/PM1b sleep with the parsed `_S5_` values, then a halt loop.
