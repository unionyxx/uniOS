# System Calls

The syscall surface is defined in `include/uapi/syscalls.h` and dispatched by a single switch in `src/kernel/core/syscall.cpp`.

## ABI

Userspace invokes syscalls with the `syscall` instruction via inline wrappers (`src/usr/libc/syscall.h`):

- Number in `rax`; arguments in `rdi`, `rsi`, `rdx`, `r10`, `r8`, `r9`; return value in `rax`. `rcx` and `r11` are clobbered.
- Per-core MSRs: `STAR` (kernel CS `0x08`, user selector base with the AMD SYSRET quirk), `LSTAR` = `syscall_entry`, `SFMASK` clears TF/IF/DF/NT/RF/AC, `EFER.SCE` enabled.
- The entry path (`src/arch/x86_64/boot/usermode.asm`) swaps to the kernel stack via per-CPU GS data, builds a `SyscallFrame` holding every general register plus the saved `rip/cs/rflags/rsp/ss`, and enables interrupts — syscalls run with interrupts on.
- On return, pending signals are delivered, then one `iretq` restores the frame exactly as it was saved. Nothing user-controlled reaches that `iretq` unchecked: handler addresses, `sigreturn` contexts and thread entry points are validated where they enter the kernel, because a fault there would land in ring 0.

Error conventions: a failing call returns a negative errno value (`-4` EINTR, `-9` EBADF, `-11` EAGAIN, `-12` ENOMEM, `-14` EFAULT, `-16` EBUSY, `-19` ENODEV, `-22` EINVAL, `-24` EMFILE, `-28` ENOSPC, `-32` EPIPE, `-110` ETIMEDOUT); libc reports it as `-1` with `errno`. User pointers are validated against the process VMA list; string copies are bounded; data copies use SMAP-aware fixup paths. Unknown syscall numbers return `-ENOSYS`, allowing accurate feature probing; the [compatibility baseline](compatibility.md) verifies that contract.

## Files and Descriptors

| # | Name | Purpose |
| --- | --- | --- |
| 0 | `SYS_READ` | Read from fd; stdin polls keyboard + serial |
| 1 | `SYS_WRITE` | Write to fd; stdout/stderr go to boot log / serial |
| 2 | `SYS_OPEN` | Open with O_CREAT/O_TRUNC/O_APPEND |
| 21 | `SYS_ACCESS` | Check path permissions with the caller's uid/gid |
| 3 | `SYS_CLOSE` | Close fd |
| 4 | `SYS_STAT` | Stat a path |
| 17 | `SYS_PREAD64` | Positioned read without changing the descriptor offset |
| 18 | `SYS_PWRITE64` | Positioned write without changing the descriptor offset |
| 22 | `SYS_PIPE` | Create a pipe (two fds) |
| 33 | `SYS_DUP2` | Duplicate fd |
| 78 | `SYS_GETDENTS` | Stateful readdir: one entry per call |
| 83 | `SYS_MKDIR` | Create directory |
| 87 | `SYS_UNLINK` | Delete file |
| 95 | `SYS_UMASK` | Return the old mask and set the thread group's file-creation mask |
| 224 | `SYS_RENAME` | Rename file or directory |
| 225 | `SYS_RMDIR` | Remove empty directory |
| 277 | `SYS_FTRUNCATE` | Resize an open file; active mappings return `EBUSY` |
| 307 | `SYS_TRUNCATE` | Resize a file by path; also active mappings return `EBUSY` |
| 308 | `SYS_CHMOD` | Change a file's mode by path, as the filesystem can represent it |
| 309 | `SYS_FCHMOD` | Change an open file's mode |
| 310 | `SYS_CHOWN` | Confirm root as owner; any other owner fails with `EPERM` |
| 311 | `SYS_FCHOWN` | Confirm root as owner of an open file |
| 312 | `SYS_UTIMENSAT` | Set access and modification times; `UTIME_NOW`/`UTIME_OMIT`, NULL for now, and `AT_SYMLINK_NOFOLLOW` |
| 313 | `SYS_FUTIMENS` | Set times on an open file |
| 314 | `SYS_STATFS` | Read the owning filesystem's block size, total blocks and free blocks |
| 315 | `SYS_LINK` | Create a hard link to a regular file on the same filesystem |
| 316 | `SYS_SYMLINK` | Store target text as a symbolic link |
| 317 | `SYS_READLINK` | Read a symbolic link's target text without following it |
| 279 | `SYS_FSIZE` | Size of an open file (used to validate memfd buffers) |
| 280 | `SYS_SYNC` | Flush page cache and filesystem state |
| 281 | `SYS_LSEEK` | Reposition fd offset (`SEEK_SET/CUR/END` from `uapi/fs.h`) |

## Processes, Threads, Signals

| # | Name | Purpose |
| --- | --- | --- |
| 13 | `SYS_SIGACTION` | Install or query a signal handler |
| 14 | `SYS_SIGPROCMASK` | Change the calling thread's blocked mask (`SIG_BLOCK/UNBLOCK/SETMASK`; arg4 is `sizeof(sigset_t)`) |
| 15 | `SYS_SIGRETURN` | Return from a signal handler |
| 16 | `SYS_IOCTL` | Device-specific control; `ENOTTY` when unsupported |
| 127 | `SYS_SIGPENDING` | Read the calling thread's pending set (arg2 is `sizeof(sigset_t)`) |
| 130 | `SYS_RT_SIGSUSPEND` | Replace the mask, sleep until a signal is pending, restore the old mask |
| 131 | `SYS_SIGALTSTACK` | Configure/query the calling thread's alternate handler stack |
| 234 | `SYS_TGKILL` | Send a signal to one TID in a thread group, with `SI_TKILL` |
| 24 | `SYS_YIELD` | Voluntary reschedule |
| 37 | `SYS_KILL` | Send a signal to a pid |
| 39 | `SYS_GETPID` | Current pid |
| 57 | `SYS_FORK` | Clone the process (CoW) |
| 59 | `SYS_EXEC` | Replace the process image |
| 60 | `SYS_EXIT` | Exit with status; kills the other live threads in the group |
| 61 | `SYS_WAIT4` | Wait for exit, stop, or continued events (`WNOHANG` = 1, `WUNTRACED` = 2, `WCONTINUED` = 8) |
| 62 | `SYS_GETPROCS` | Snapshot the process list |
| 100 | `SYS_TIMES` | Sampled self/waited-child CPU times and current monotonic ticks |
| 102 | `SYS_GETUID` | Current thread-group uid |
| 103 | `SYS_GETGID` | Current thread-group gid |
| 105 | `SYS_SETUID` | Set the whole thread group's uid; root only, otherwise `-EPERM` |
| 271 | `SYS_THREAD_CREATE` | Create a thread sharing the address space and fd table |
| 297 | `SYS_THREAD_EXIT` | Terminate only the calling thread (never returns) |
| 298 | `SYS_THREAD_DETACH` | Mark a child thread detached (self-reap, no join) |

`SYS_SETUID` applies to every thread in the caller's group under the scheduler lock. Root may select any 32-bit uid; after the group becomes nonzero, all later `SYS_SETUID` calls fail with `-EPERM`, so it cannot restore UID 0. Fork inherits the uid into a separate group and exec preserves it.

Thread syscalls: `SYS_THREAD_CREATE(entry, arg, stack_top, flags, stack_lo, stack_size)` builds the entry frame from the caller's live syscall frame (user segments and rflags carry over; `arg` reaches the entry in `rdi`) and returns the new thread's pid, or `-22` for a null entry/stack_top/frame, `-12` when the thread's TLS block cannot be allocated or installed, `-14` when the recorded TLS template VAs are not readable (a bad template, not a memory shortage), and `-11` while an exec is tearing the caller's thread group down (the group is being replaced; retry after the exec resolves). `flags` (arg4) honors `THREAD_DETACHED` (`uapi/syscalls_ext.h`) — the thread is created detached, never waitable — and ignores unknown bits; `stack_lo`/`stack_size` (arg5/arg6) record a range that `SYS_THREAD_EXIT` unmaps, with 0/0 keeping the caller-managed stack of the original form. `SYS_THREAD_EXIT(status)` ends only the calling thread after unmapping its recorded range and TLS mapping; `SYS_THREAD_DETACH(tid)` returns `-10` when `tid` is not a live child thread (forked children lead their own group). Threads are processes with their own pids: `SYS_GETPID` in a thread returns the thread pid, and a joinable thread is reaped by `SYS_WAIT4` from its creator. See [Processes — Threads](processes.md#threads) and [Processes — Thread-Local Storage](processes.md#thread-local-storage).

## Memory

| # | Name | Purpose |
| --- | --- | --- |
| 9 | `SYS_MMAP` | Anonymous, memfd, or demand-paged regular-file mapping |
| 10 | `SYS_MUNMAP` | Unmap a range |
| 270 | `SYS_FUTEX` | FUTEX_WAIT / FUTEX_WAKE (WAIT takes a relative timeout in arg4; wakes are matched by the physical address of the 32-bit word) |
| 272-274 | `SYS_EPOLL_CREATE/CTL/WAIT` | Epoll instances over fds |
| 275 | `SYS_MPROTECT` | Change protections on mapped pages |
| 276 | `SYS_MEMFD_CREATE` | Anonymous memory-file fd (max 16 MiB) |

Regular-file mappings support uniFS and FAT32 with page-aligned offsets. `MAP_PRIVATE` starts read-only and uses COW on writes; `MAP_SHARED` shares cache pages and marks them dirty before granting writes. Writable shared mappings require a writable descriptor and storage access, `O_WRONLY` is rejected for every mapping, unsupported file types return `ENODEV`, and invalid alignment or arithmetic returns `EINVAL`. Closing the descriptor does not invalidate the VMA. `SYS_MPROTECT` accepts nonpresent pages and rejects adding write access to a shared mapping that was not authorized for it.

Futex: `FUTEX_WAIT(uaddr, expected, timeout_ms)` takes a relative timeout in milliseconds (arg4; 0 = infinite, sub-tick timeouts round up to one timer tick) and returns `-11` when the word holds a different value, `-110` on expiry, `-12` when the timed-wait registration cannot be allocated, and `-4` when a fatal signal interrupts the wait (both the timed and untimed waits recheck fatal signals right before parking). `FUTEX_WAKE(uaddr, count)` wakes up to `count` waiters parked on that exact word — the count is literal, POSIX-style, so 0 wakes none — and returns how many it woke; the word is keyed by physical address, so the same shared frame mapped at different virtual addresses — cross-process shared memfd pages — still matches.

## Sockets

| # | Name | Purpose |
| --- | --- | --- |
| 41-43 | `SYS_SOCKET/CONNECT/ACCEPT` | Create an AF_INET/AF_UNIX descriptor, connect it, or accept a stream child |
| 44-45 | `SYS_SENDTO/RECVFROM` | Flat-buffer socket I/O with optional addresses |
| 46-47 | `SYS_SENDMSG/RECVMSG` | Iovec messages and bounded ancillary data |
| 48-52 | `SYS_SHUTDOWN/BIND/LISTEN/GETSOCKNAME/GETPEERNAME` | Connection and address management |
| 54-55 | `SYS_SETSOCKOPT/GETSOCKOPT` | Socket options, including `SO_DOMAIN`, `SO_PROTOCOL`, and `SO_RCVTIMEO` |

Message payloads are capped at 65535 bytes and ancillary buffers at 4096 bytes. The syscall layer deep-copies the message, iovec array, each referenced segment, address, and control buffer before socket dispatch. AF_UNIX `SCM_RIGHTS` accepts at most 16 descriptors per message; receiver installation is atomic and leaves the record queued on `EMFILE`. Passing AF_UNIX socket descriptors is rejected until cyclic in-flight references have a collector. See [Networking — Socket API](networking.md#socket-api).

## Display, GUI, Input, Sound

| # | Name | Purpose |
| --- | --- | --- |
| 205-207 | `SYS_SOUND_PLAY/WRITE/CONFIG` | `PLAY`: file playback via the kernel parser. `WRITE`: streaming PCM push (fails without an open stream). `CONFIG`: card format |
| 282 | `SYS_SOUND_STREAM_OPEN` | Open streaming playback (rate, channels, 16-bit); stops previous playback |
| 283 | `SYS_SOUND_STREAM_END` | No more stream data; drain queued PCM then auto-close (immediately when nothing was queued) |
| 284 | `SYS_SOUND_STOP` | Abort the stream and stop the card |
| 285 | `SYS_SOUND_PAUSE` | Pause stream playback (idempotent; latches if DMA has not started) |
| 286 | `SYS_SOUND_RESUME` | Resume stream playback (idempotent; clears a latched pause) |
| 287 | `SYS_SOUND_STATUS` | Fill `sound_status` (`uapi/sound.h`): played/queued bytes, format, flags (`paused` includes the latch, `owned` marks the caller's own stream) |
| 288 | `SYS_SOUND_VOLUME` | Card master volume 0-100 |
| 208 | `SYS_FB_INFO` | Framebuffer geometry |
| 209 | `SYS_FB_MMAP` | Map the framebuffer at `0x200000000` (WC) |
| 210 | `SYS_GET_EVENT` | Pop an event from the process queue (blocking flag) |
| 211 | `SYS_FB_FLUSH` | Store fence for WC writes |
| 212 | `SYS_FB_BLIT` | Full-frame blit from a user buffer |
| 214 | `SYS_FB_BLIT_RECT` | Rect blit |
| 244 | `SYS_POST_EVENT` | Push an event into another process's queue |
| 245 | `SYS_GUI_REGISTER_WM` | Caller becomes the window manager; root only, otherwise `-EPERM` |
| 246 | `SYS_GUI_SET_FOCUS` | WM-only: set the focused pid |
| 247-262 | `SYS_DISPLAY_*` | KMS-style display API (see below) |
| 289 | `SYS_INPUT_ENUM_DEVICES` | Fill `InputDeviceInfo[]` (`uapi/input.h`); returns total count |
| 290 | `SYS_INPUT_SET_POINTER_SPEED` | Q8 multiplier (256 = 1.0x, clamped 16-1024) applied to mouse deltas; root only |
| 291 | `SYS_INPUT_SET_REPEAT_RATE` | USB HID key-repeat delay_ms and rate_ms; root only |
| 292 | `SYS_INPUT_SET_DEVICE_ENABLED` | Enable/disable an input source by stable id (PS/2 sentinel or USB slot); root only |
| 293 | `SYS_NET_STATUS` | Fill `NetStatus` (`uapi/syscalls_ext.h`): ip/netmask/gateway/dns (host order), link_up, configured, nic |
| 294 | `SYS_SOCKET_STATE` | Socket state: `NET_TCP_*` (mirrors kernel TcpState) for TCP handles, `NET_SOCK_UDP_OPEN` for UDP; `-9` EBADF for unused/invalid handles |
| 295 | `SYS_PING` | One blocking ICMP echo probe `(ip, timeout_ms, *rtt_ms)`: 0 + rtt, `-110` ETIMEDOUT, `-19` ENODEV, `-16` EBUSY (probe ring full), `-14` EFAULT |
| 296 | `SYS_NET_RENEW` | Force a full DHCP exchange; root only. Returns 0 on ACK, `-11` EAGAIN before net_init, `-19` ENODEV, `-16` EBUSY (renew in flight), `-100` ENETDOWN |

Display syscalls: `GET_CAPS` 247, `PRESENT` 248, `WAIT` 249, `GET_STATUS` 250, `QUERY_CONNECTORS` 252, `GET_MODES` 253, `SET_MODE` 254, `BUFFER_CREATE` 255, `BUFFER_MAP` 256, `BUFFER_DESTROY` 257, `COMPOSE_SUBMIT` 258, `EVENT_WAIT` 259, `ATOMIC_COMMIT` 260, `BUFFER_SET_WM_ACCESS` 261, `SURFACE_IMPORT` 262. Present requests carry up to 128 damage rects; compose requests up to 32 layers and 32 damage rects. See [Display](display.md).

Input syscalls: `ENUM_DEVICES` 289 fills an array of `InputDeviceInfo` (PS/2 mouse/keyboard plus one entry per USB HID mouse/keyboard stream) and returns the total count (entries beyond the caller's buffer are truncated). `SET_POINTER_SPEED` scales raw mouse deltas before accumulation (orthogonal to the PS/2 acceleration curve); `SET_REPEAT_RATE` tunes the USB HID software repeat; `SET_DEVICE_ENABLED` freezes a source at the driver (its state is preserved, not zeroed). All three setters return `-EPERM` for non-root callers; enumeration remains ungated. See [Input](input.md).

## Shared Memory

| # | Name | Purpose |
| --- | --- | --- |
| 240 | `SYS_SHM_GET` | Allocate a block (max 16 MiB), returns id 0-63 |
| 241 | `SYS_SHM_MAP` | Map at `0x300000000 + id * 16 MiB` |
| 242 | `SYS_SHM_FREE` | Unmap and release |
| 243 | `SYS_SHM_INFO` | Block size |
| 251 | `SYS_SHM_UNMAP` | Unmap only |
| 263 | `SYS_SHM_GET_OWNER` | Owner pid |

Syscall 278 is reserved. The former WM-only `SYS_FD_TRANSFER` was removed after window-buffer transfer moved to AF_UNIX `SCM_RIGHTS`.

## Name Resolution

| # | Name | Purpose |
| --- | --- | --- |
| 235 | `SYS_RESOLVE` | DNS hostname to IPv4 |

Sockets use the descriptor-based calls 41-55 listed above. See [Networking](networking.md).

## System

| # | Name | Purpose |
| --- | --- | --- |
| 169 | `SYS_REBOOT` | Reboot; root only, otherwise `-EPERM` |
| 231 | `SYS_POWEROFF` | ACPI poweroff; root only, otherwise `-EPERM` |
| 34 | `SYS_PAUSE` | Sleep until a deliverable signal; always `-EINTR` |
| 35 | `SYS_NANOSLEEP` | Sleep for a timespec; `-EINTR` with the remaining time, never restarted by `SA_RESTART` |
| 96 | `SYS_GETTIMEOFDAY` | UTC timeval; obsolete timezone output is zero |
| 304 | `SYS_CLOCK_GETTIME` | Realtime or monotonic timespec |
| 305 | `SYS_GETITIMER` | Read the thread group's `ITIMER_REAL` remaining time and interval |
| 306 | `SYS_SETITIMER` | Arm, reprogram, or cancel `ITIMER_REAL`, returning the previous timer |
| 201 | `SYS_GETTIME` | Local wall clock: RTC + NTP offset + display zone (see [Time](time.md)) |
| 299 | `SYS_SET_TIME` | Discipline UTC from an NTP epoch; root only. Seconds since 1970, accepted range 2000..2100, else `-22` EINVAL |
| 300 | `SYS_SET_TIMEZONE` | Display zone offset in minutes; root only. Range -840..840, else `-22` EINVAL |
| 301 | `SYS_GET_UTC_EPOCH` | Current UTC epoch seconds (RTC + NTP offset, no display zone) |
| 202 | `SYS_GETUPTIME` | Seconds since boot |
| 203 | `SYS_GETMEMINFO` | Total/free/used memory |
| 204 | `SYS_GETSYSINFO` | Kernel commit, bootloader, timer Hz, CPU count, debug flag |
| 213 | `SYS_GET_TSC_FREQ` | Calibrated TSC frequency in MHz (0 if uncalibrated) |
| 215 | `SYS_GET_TICKS` | Raw timer ticks |
| 216 | `SYS_SLEEP_MS` | Sleep for at least the given milliseconds (real sleep, signal-interruptible) |
| 226 | `SYS_GETVOLUMES` | Volume list (max 16) |
| 227/228 | `SYS_STORAGE_GET_MODE/SET_MODE` | Storage guard mode; SET is WM-only |
| 232 | `SYS_SET_QUIET` | Toggle boot framebuffer logging |
| 236 | `SYS_GETRANDOM` | Up to 64 KiB from a seeded xorshift* PRNG (not cryptographic) |
