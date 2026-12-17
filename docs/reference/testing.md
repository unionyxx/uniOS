# Testing

Kernel tests use the `KTEST()` macro (`include/kernel/ktest.h`); system-level validation boots real images in QEMU and watches the serial log.

## ktest Framework

- `KTEST(name)` defines a test function and registers a `KTestCase{name, func}` in the `.ktests` linker section, bracketed by `__ktests_start`/`__ktests_end`.
- `ktest_run_all()` walks the section, runs each test, records failures with condition/file/line, and prints a pass/fail summary.
- Assertions: `KTEST_EXPECT` (returns from the test on failure) and `KTEST_EXPECT_EQ`. The first failure prints `ktest failure: <name> failed: <condition> (<file>:<line>)`; QEMU smoke treats that prefix as an immediate failure so a later crash cannot hide the original assertion.
- Tests run only in debug builds, after filesystem mounts and before SMP bring-up. Release builds boot straight to the desktop.
- The suite runs with interrupts enabled (BSP-local, before SMP): timed waits need real timer ticks, and the tick counter only advances from the timer IRQ — parked waiters would hang without it. `kmain` restores IF=0 before SMP bring-up, which expects to enter that way.
- Test files live next to the code they cover as `*_tests.cpp`: PMM/VMM/heap tests in `src/mm/tests/`, scheduler/SMP/syscall tests in `src/kernel/tests/`, congestion-control and DNS tests in `src/net/`.
- Test-side raw accesses to user-mapped pages (fixtures reading/writing through user VAs) ride `KSTAC()`/`KCLAC()` from `include/kernel/user_ptr.h`, so the suite keeps passing the day CR4.SMAP is turned on.

Notable coverage: zeroed-frame and double-free guards, HHDM round trips, non-owning external mappings through fork/mprotect/unmap/teardown, xHCI raw DMA ownership round trips, heap realloc patterns and calloc overflow, ready-queue state guards, exactly-once enqueue across cores, per-CPU sanity, a threaded stress mix (heap churn, irqsave spinlocks, mutex handoff), fd-table fork-copy/thread-share/refcount and concurrent close/scan stress, thread-group exit (including a sibling blocked in a futex wait), thread exit unmap + detach routing, timed futex waits (word-matched wakes, registry scaling past the old fixed-table capacity, tick round-up, arm-before-queue races), timed-wait clear semantics, aligned-alloc metadata round-trips and stale-header rejection, PMM zone/DMA32 bounds and exhaustion, mmap OOM rollback ordering with fault injection, timekeeping monotonicity/clamp/tier reporting, kernel-stack guard-page mapping and recycling, timekeeping tier reporting, static TLS (block/TCB install layout, per-thread template clone, exit unmap, fork carry-over, and PT_TLS parse including the kernel-half `p_vaddr` rejection), TCP congestion policy, and hostile DNS input.

The FAT32 ramdisk tests exercise aligned and partial writes plus arbitrary-size truncation: zero-filled growth from unallocated and sparse files, partial-cluster shrink/regrowth, cluster-boundary and zero sizes, FAT and directory persistence, corrupt-chain rejection, space exhaustion, injected data/FAT/directory write failures with rollback, dirty-page writeback before a cached `ftruncate`, and sequential read cursors measured in sectors. A write-through FAT-sector cache is checked for correct entry updates, cache-hit reads, and explicit invalidation after externally injected corruption.

File-VM ktests cover demand faults, shared physical identity, private COW, close-before-fault, nonpresent `mprotect`, partial `munmap`, read-only shared-write rejection, and truncation exclusion. Deterministic hooks verify late shared stores and `pwrite` during writeback, protection changes during file I/O and dirty faults, and zero invalidation calls for untouched nonpresent ranges. ELF file tests inspect nonpresent complete pages, exact backing offsets, eager edge pages, nonpresent BSS, TLS setup, non-congruent fallback selection, and backing-registration cleanup after forced loader failure.

## Smoke Suites

```sh
meson test -C build/debug --suite smoke --print-errorlogs
```

The harness (`tools/qemu_smoke.py`) boots `boot.img` and the El Torito `uniOS.iso` headless with serial on stdio and enforces:

- Success markers: `first desktop frame submitted` (always), `ktest suite passed` and `task teardown audit: PASS` (debug builds).
- Failure markers: the first `ktest failure:`, `ktest suite failed`, `UNHANDLED EXCEPTION`, `KERNEL PANIC`, AP bring-up failures, and `task teardown audit: FAIL` (debug builds).

The suite runs four variants: disk and CD-ROM boots at 512 MiB (`qemu-smoke`, `qemu-smoke-iso`) and at 8 GiB with two cores (`qemu-smoke-highmem`, `qemu-smoke-iso-highmem`). The CD tests attach no hard disk, covering El Torito discovery and the session-only storage path. High memory puts physical RAM above 4 GiB and covers the handoff identity-map cleanup, anonymous mappings, TLS installation, `mprotect`, and DMA32 allocation of the AP trampoline page tables in that layout. Debug builds also require the `smp: scheduler ready on 2 CPUs` marker; release suppresses that boot log and keeps the desktop and failure-marker checks.

Debug builds also run a userspace thread self-test: the deferred boot-services task `kernel_exec`s `/bin/threadtest.elf` (plain C, `crt0 + libc`, no GUI) after the net self-test spawn. It exercises create (with cross-thread fd visibility), mutex, condvar (timedwait timeout cycles), join, detach, tls, wavprobe, procfs, and privilege scenarios, exits nonzero when any scenario fails, and prints one serial summary line:

`thread self-test summary: create=PASS mutex=PASS cond=PASS join=PASS detach=PASS tls=PASS wavprobe=PASS proc=PASS priv=PASS`

The tls scenario pins the per-thread contract end-to-end: four workers each run 5000 increments on their own `__thread` counter and return 5000 through the exit channel (a shared block would split the 20000 increments), the main thread's counter must stay zero, a nonzero-initialized `__thread` canary must read its initial value in every thread (a block shifted against the link-time TPOFF corrupts initialized variables), and the TCB at `fs:0` must self-identify and carry the `pthread_self` tid.

Debug boots also leak-check the idle loop: after each polled stage (1=input, 2=net, 3=sound, 4=scheduler yield) a probe verifies interrupts are still enabled, prints `idle: interrupts disabled by poll stage N (leak)` once per offending stage, and re-enables before the `hlt` so the boot stays alive with the leak visible in the serial log. The marker is a smoke failure token: a leaked irqsave on any poll path fails the suite loudly instead of hanging it. This probe localized the `tcp_receive()` irq-pairing leak behind issue #24.

A scheduler regression injects an already-pending unblocked signal before `scheduler_sleep(1)` and requires the fast return to release both `g_sched_lock` and its preemption reference. This covers the branch that otherwise deadlocks fatal-signal exit and eventually stalls TLB shootdowns on every CPU. The stop/continue userspace scenarios exercise actual group parking and wakeups; debug builds additionally reject any dispatch that dequeues a process already marked on-CPU, guarding against duplicate execution on two processors.

Debug boots also run a kernel task teardown audit: the `TeardownAudit` task (created after `DeferredInit`/`InitLaunch`) waits for every kernel-mode task boot created to exit **and** be reaped, and for the deferred-free list to hold no kernel-mode zombie — the leak class where a reaped kernel task's null page table once matched every other kernel task's null and its struct plus kernel stack parked forever. Each of its `scheduler_yield()` calls pumps a reap pass, so waiting also drives the deferred retries. It prints `task teardown audit: PASS` with the deferred and free-memory accounting once settled, or `task teardown audit: FAIL` after 60 s without progress (a slow-but-alive task keeps the survivor set changing; only a wedged teardown is stuck long enough to trip it).

The wavprobe scenario packs WAV byte streams with explicit little-endian helpers (no struct casts) and checks `media_audio_probe` against them: a valid stereo stream's fields, truncated buffers, corrupt magic, non-PCM format codes, 8-bit samples, payloads running past `file_size`, and a header window smaller than the file (parsing reads stay in the window while the bounds check uses the file size). The output structure must be untouched on every rejection.

The signal scenario verifies that caught dispositions survive fork, and also nests two `SA_ONSTACK` handlers, validates alternate-stack addresses and active-stack flags, rejects changes while active, checks restoration and disable behavior, and verifies fork inheritance versus new-thread reset. The fault scenario raises real CPU exceptions: a write to a `PROT_NONE` page must reach an `SA_SIGINFO` handler with `SEGV_ACCERR` and the fault address, then succeed after the handler restores write access; `ud2` and divide-by-zero must report `ILL_ILLOPC` and `FPE_INTDIV` and resume by advancing the saved RIP. A forked child that explicitly restores the default disposition must still die with `SIGSEGV` on a page fault. The child scenario checks exactly one `SIGCHLD` for an `_exit(42)` child and one for a `SIGKILL` child, with their pids, wait statuses, and `CLD_EXITED`/`CLD_KILLED` codes. It also verifies that `SA_NOCLDWAIT` and explicit `SIGCHLD = SIG_IGN` auto-reap to `ECHILD` without a notification. The jobs scenario checks caller-group and explicit-process-group wait selectors, their empty-set `ECHILD` results, stop/continue scheduling, `WUNTRACED` and `WCONTINUED`, final reaping, and `SA_NOCLDSTOP`, including stops delivered on an exception path. The time scenario checks realtime and monotonic ranges, elapsed sleep, invalid inputs, and `EINTR` plus remaining time for `nanosleep`, `pause`, and `sigsuspend` under `SA_RESTART`. It also requires self and reaped-child `times()` CPU counters to advance; both parent and child burn CPU until a real timer sample arrives, with a bounded deadline rather than assuming one fixed loop crosses a tick. Its interval-timer leg checks one-shot and periodic `SIGALRM` delivery, cancellation, remaining-time queries, `alarm` rounding, and `ENOSYS` for CPU-time timers. The PTY scenario covers canonical input and echo, raw mode, `ONLCR`, EOF, a genuinely blocking reader, nonblocking reads, raw `VMIN`/`VTIME` timers, poll, window size, foreground `SIGINT`, both `NOFLSH` modes, blocked canonical flush retries, a full-line delimiter, controlling-terminal validation, `/dev/tty`, `TIOCGPTPEER`, master-side `SIGHUP`, hangup, and slot recycling through `openpty`. Its job-control children cover caught and default-stop `SIGTTIN`, blocked-read `EIO`, caught and blocked `SIGTTOU`, final `SIGKILL` reaping while stopped, and `TCSADRAIN` waiting until the master consumes pending output. The terminal scenario starts the real `/bin/shell.elf` in a new session with a controlling raw PTY. It covers foreground external commands and pipelines, background sleep and stop jobs, `jobs`, `bg`, `fg`, a background pipeline, completed-job statuses, and terminal ownership returning to the shell. It then executes `exit`, drains final output, requires last-slave `EIO`, verifies a clean reap and status 0, and recycles the slot again.

The proc scenario checks version, uptime and PMM-backed memory values, live mount records, `/proc/self` versus numeric-pid status, exact NUL-separated cmdline data, offset/short reads, read-only writes, and fixed plus dynamic directory entries. It then forks a child, opens its status, kills and reaps it, and requires `ESRCH` from the old descriptor, `ENOENT` from a new lookup and removal from `/proc`. The exec scenario additionally checks the replaced image's complete argv and environment blobs through procfs.

The priv scenario forks a root child and creates a worker that changes the whole child thread group to uid 1000. The group leader must observe the drop, attempts to select uid 0 or another nonzero uid must return `-EPERM` without changing the uid, and the parent must remain uid 0. From that non-root child it requires `-EPERM` for reboot, poweroff, WM registration, wall-clock and timezone changes, DHCP renew, pointer-speed and repeat-rate changes, and device enable changes. It also confirms that UTC, network-status, and input-device queries still work. The normal desktop-frame marker in the same boot proves that the root-launched WM and desktop remain unaffected.

The filevm scenario runs on FAT32 when `/data` is available and the RAM-backed root otherwise. It covers offset mappings, descriptor close before any fault, clean never-faulted unlink/rename exclusion after sync, fork before first fault, shared and private writes in the child, late private-fault visibility and parent COW, reopen/`pread` coherence, shared aliases, alias-driven file growth and `stat`, and `EBUSY` truncation while mapped. Its pressure leg fills the cache with two 768 KiB files, then verifies a small FAT32 mapping before and after eviction. The exec scenario also calls a previously untouched text function and checks aligned initialized-data COW and demand-zero BSS pages.

The libc scenario checks numeric base/prefix handling, exact signed and unsigned limits, overflow and end pointers, ASCII ctype, nonlocal jumps, sorting, string spans and duplication, signal/raise, decimal conversion and formatting, identity/sysconf, access flags, and umask's effect on created modes. It also checks `/data`/`/Users`/`/Volumes` storage-path classification and component boundaries, plus default/custom/detached pthread attributes and a custom-stack join. Its configuration-recovery leg replaces a file twice, simulates interruption with only the backup present, requires fallback recovery and backup cleanup, then verifies that an open original makes replacement fail without changing its contents. The stdio scenario writes and rereads real files through buffered streams, checks `fgets`, `ungetc`, positions, large direct transfers, custom buffers, `fdopen`, `fflush(NULL)`, long formatted output, `snprintf` return semantics, and directory iteration after creating files/folders through both `/` and the canonical home. The zlib scenario runs the staged, unmodified upstream zlib 1.3.1 example and minigzip executables. It validates the example's version/compression/gzip/inflate/sync/dictionary output, checks a 32769-byte minigzip roundtrip byte-for-byte, and decompresses a deterministic host-generated gzip fixture against its staged expected bytes. See [Porting static C software](ports.md#upstream-zlib) for the recipe and artifact checks. The dash scenario runs the staged, unmodified upstream dash 0.5.12 through noninteractive builtins, redirection, variables, nested external execution, exit statuses, and a real script, then drives interactive `jobs`/`bg`/`fg` on a controlling PTY. See [Upstream dash](ports.md#upstream-dash) for its recipe and exact support boundary. The coreutils scenario runs every native core utility by its `/bin` name with files, options and error cases, comparing standard output, standard error and exit status exactly, joins two utilities with a real pipe, and runs a three-stage pipeline under upstream `dash` to prove `PATH` lookup of the command names. See [Core utilities](utilities.md#testing). The Unix scenario exercises abstract and `/tmp` pathname stream/datagram sockets through libc, socket metadata and directory entries, stale-name/unlink/rebind behavior, iovec messages, truncation, peeking, shutdown, and an `SCM_RIGHTS` memfd with shared offset and close-on-exec behavior. Kernel tests additionally cover binary abstract names, close/rebind, malformed rights, duplicate descriptors, control truncation, and `EMFILE` requeue. The suite's pass condition is not the full sentence: it greps the scenario field tokens, including debug-gated success markers `create=PASS`, `mutex=PASS`, `cond=PASS`, `join=PASS`, `detach=PASS`, `tls=PASS`, `wavprobe=PASS`, `proc=PASS`, `priv=PASS`, `exec=PASS`, `sig=PASS`, `fault=PASS`, `child=PASS`, `jobs=PASS`, `time=PASS`, `pty=PASS`, `libc=PASS`, `stdio=PASS`, `zlib=PASS`, `dash=PASS`, `coreutils=PASS`, `filevm=PASS`, `unix=PASS`, and `term=PASS`, plus failure markers on their `=FAIL` spellings and on `net=FAIL`. The tokens are substrings matched anywhere in the serial log, and they appear only in the summary line (the app's per-scenario log lines use spaces, never `=`), so they need no line anchoring. In a release tree the markers do not exist, so the suite reduces to the desktop-frame marker. The app is also runnable from the shell.

SMP suites are opt-in and heavier:

```sh
meson test -C build/debug --suite smoke-smp     # 2 cores
meson test -C build/debug --suite smoke-smp4    # 4 cores; also requires "smp: scheduler ready on 4 CPUs"
meson test -C build/debug --suite smoke-smp8    # 8 cores; also requires "smp: scheduler ready on 8 CPUs"
meson compile -C build/debug smp-soak           # repeated 4-core boots, sessions held briefly
meson compile -C build/debug smp8-soak          # repeated 8-core boots with the full smoke checks
```

The USB suite boots the ISO with an xHCI controller, USB keyboard, and USB mouse. In addition to real controller enumeration, the debug ktest suite reconstructs and frees a two-page raw DMA allocation, checking virtual/physical field order, byte units, unmapping, and PMM refcounts used by xHCI slot cleanup:

```sh
meson test -C build/debug --suite smoke-usb
```

The audio suite boots with the silent AC97 card attached so the ktest sound branch actually runs:

```sh
meson test -C build/debug --suite smoke-audio
```

The ktest `media_sound_stream_api` card-present branch (stream open/write/status, pause-latch during the pre-fill window, stop) prints `soundstream ktest: PASS`, which gates this suite; the plain smoke suite boots without a sound card, so the branch is skipped there and the marker is absent. In a release tree the suite reduces to the plain boot markers.

The network suite boots with slirp user networking and is a real E2E exercise of the stack:

```sh
meson test -C build/debug --suite smoke-net
```

`tools/smoke_net.py` starts a host-side `http.server` on `127.0.0.1:8931` and a small SNTP responder on `127.0.0.1:8123` (slirp maps the guest's `10.0.2.2` to host loopback; the NTP port is unprivileged so CI needs no root), boots the debug image with an e1000 NIC, and asserts the debug net self-test summary line printed after `net_init()`: `arp=PASS` (slirp answers ARP for the gateway), `ping=PASS` (slirp answers ICMP echo), `http=PASS` (the self-test downloads `/hello.txt` over TCP and checks the marker bytes), and `ntp=PASS` (the self-test sends a real SNTP request, validates the originate nonce, and disciplines the wall clock through `wallclock_set_utc_epoch`). The DNS leg is informational — host-resolver dependent — and never gates; the NTP leg SKIPs when no responder answers (plain interactive boots). Net markers exist only in debug builds, so in a release tree the suite reduces to the desktop-frame marker.

Timeouts scale with the machine: Linux without KVM access runs under TCG with much larger budgets (CI grants the runner KVM access and falls back to TCG when `/dev/kvm` is unusable). Test boots pass QEMU `-snapshot`, so every suite's writes land in a throwaway overlay and no test boot leaks state into `boot.img`. Disk variants can run concurrently without fighting over the image's write lock; CD/xHCI variants are serialized to avoid starving the guest's wall-clock-sensitive scenarios on small CI hosts.

## POSIX Compatibility Baseline

The same debug boots also launch `/bin/posixtest.elf`, a libc-only app with stable named cases for the first POSIX compatibility matrix. It supports `--list` and `--case <name>` from the shell. Each selected case reports `PASS`, `FAIL`, `XFAIL`, or `XPASS`; a summary and `posixtest baseline=PASS` are required smoke markers. An unexpected case failure or `posixtest baseline=FAIL` fails smoke. XFAILs are limited to confirmed deviations, while an XPASS is fatal so a behavior fix must also promote the stale expected-failure entry. Child waits are bounded and failure paths kill and reap their children.

The current matrix covers errno translation, native system information, process IDs, fork/exec/wait, signal wait status, process groups and sessions, and signal masks, pending signals, and dispositions. Unknown-syscall `ENOSYS` reporting and fork caught-disposition inheritance are required PASS cases; there are currently no XFAIL entries. A baseline pass is not a POSIX completeness claim. See [POSIX Compatibility Baseline](compatibility.md) for the exact cases, current results, and command-line contract.

## What to Run When

- **Boot / kernel start / display / init changes**: must boot in QEMU (serial + graphical) and pass the smoke suite.
- **Storage / `/data` changes**: exercise a path that mounts the FAT32 `UNI_DATA` volume (the default `boot.img` run does this). Debug ktests verify the boot directories and canonical home, `/Users` alias identity and guarded access, single data-volume registration, and the volatile no-data fallback. The smoke suite's ISO cases cover that fallback.
- **Network stack changes**: `--suite smoke-net` (DHCP, ARP, ICMP, TCP download E2E).
- **Sound / streaming playback changes**: `--suite smoke-audio` (ktest stream lifecycle incl. the pause latch, on the AC97 card).
- **ISO, xHCI, or USB lifetime changes**: the plain smoke suite plus `--suite smoke-usb`.
- **Scheduler / SMP changes**: the SMP suites, plus `smp-soak` for scheduling work.
- **Thread / pthread changes**: the plain smoke suite — the debug threadtest markers assert the pthread surface end-to-end.
- **Anything touching docs build**: `meson compile -C build/debug wiki` (strict link checking fails on broken references).

## CI

`.github/workflows/ci.yml` builds debug and release, runs the smoke suite and the smoke-net suite on the debug image, then lint (cppcheck) and a format check (`git diff --exit-code` after `format`). Lint and format are continue-on-error; keep the tree format-clean locally.
