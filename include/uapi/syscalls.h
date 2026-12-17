#pragma once

#include <stdint.h>

#define SYS_READ 0
#define SYS_WRITE 1
#define SYS_OPEN 2
#define SYS_ACCESS 21
#define SYS_CLOSE 3
#define SYS_STAT 4
#define SYS_LSTAT 6
#define SYS_FSTAT 5
#define SYS_POLL 7
#define SYS_MMAP 9
#define SYS_MUNMAP 10
#define SYS_PREAD64 17
#define SYS_PWRITE64 18
#define SYS_READV 19
#define SYS_WRITEV 20
#define SYS_PIPE 22
#define SYS_DUP 32
#define SYS_YIELD 24
#define SYS_PAUSE 34
#define SYS_NANOSLEEP 35
#define SYS_GETPID 39
#define SYS_GETTIMEOFDAY 96
#define SYS_CLOCK_GETTIME 304
#define SYS_GETITIMER 305
#define SYS_SETITIMER 306
/* File attributes (extended: return negative errno). UTIMENSAT and FUTIMENS
 * take two struct timespec whose tv_nsec may be UTIME_NOW or UTIME_OMIT, or
 * NULL for the current time; the times are stored with FAT32's two-second
 * resolution. */
#define SYS_TRUNCATE 307
#define SYS_CHMOD 308
#define SYS_FCHMOD 309
#define SYS_CHOWN 310
#define SYS_FCHOWN 311
#define SYS_UTIMENSAT 312
#define SYS_FUTIMENS 313
/* Filesystem capacity: path, struct statfs output. */
#define SYS_STATFS 314
#define SYS_LINK 315
#define SYS_SYMLINK 316
#define SYS_READLINK 317

/* Sockets: Linux x86-64 numbers. A socket is a file descriptor. */
#define SYS_SOCKET 41
#define SYS_CONNECT 42
#define SYS_ACCEPT 43
#define SYS_SENDTO 44
#define SYS_RECVFROM 45
#define SYS_SENDMSG 46
#define SYS_RECVMSG 47
#define SYS_SHUTDOWN 48
#define SYS_BIND 49
#define SYS_LISTEN 50
#define SYS_GETSOCKNAME 51
#define SYS_GETPEERNAME 52
#define SYS_SETSOCKOPT 54
#define SYS_GETSOCKOPT 55
#define SYS_SETPGID 109
#define SYS_SETSID 112
#define SYS_GETPGID 121
#define SYS_GETSID 124
#define SYS_SIGALTSTACK 131
#define SYS_GETPGRP 132
#define SYS_FORK 57
#define SYS_EXEC 59
#define SYS_EXIT 60
#define SYS_WAIT4 61
#define WNOHANG 1
#define WUNTRACED 2
#define WCONTINUED 8
#define SYS_GETPROCS 62
#define SYS_GETDENTS 78
#define SYS_MKDIR 83
#define SYS_UNLINK 87
#define SYS_TIMES 100
#define SYS_GETUID 102
#define SYS_GETGID 103
#define SYS_SETUID 105
#define SYS_UMASK 95
#define SYS_REBOOT 169
#define SYS_GETTIME 201
#define SYS_GETUPTIME 202
#define SYS_GETMEMINFO 203
#define SYS_GETSYSINFO 204

#define SYS_FB_INFO 208
#define SYS_FB_MMAP 209
#define SYS_FB_FLUSH 211
#define SYS_FB_BLIT 212
#define SYS_FB_BLIT_RECT 214
#define SYS_GET_TICKS 215
#define SYS_SLEEP_MS 216
#define SYS_GET_TSC_FREQ 213
#define SYS_GET_EVENT 210
#define SYS_SOUND_PLAY 205
#define SYS_SOUND_WRITE 206
#define SYS_SOUND_CONFIG 207
#define SYS_DUP2 33
#define SYS_POWEROFF 231
#define SYS_SET_QUIET 232

/* Descriptor, process and time calls that share their Linux x86-64 numbers. */
#define SYS_FCNTL 72
#define SYS_GETCWD 79
#define SYS_CHDIR 80
#define SYS_GETTID 186
#define SYS_GETDENTS64 217

#define SYS_RENAME 224
#define SYS_RMDIR 225
#define SYS_GETVOLUMES 226
#define SYS_STORAGE_GET_MODE 227
#define SYS_STORAGE_SET_MODE 228
#define SYS_RESOLVE 235
#define SYS_GETRANDOM 236

#define SYS_SHM_GET 240
#define SYS_SHM_MAP 241
#define SYS_SHM_FREE 242
#define SYS_SHM_INFO 243
#define SYS_POST_EVENT 244
#define SYS_GUI_REGISTER_WM 245
#define SYS_GUI_SET_FOCUS 246
#define SYS_DISPLAY_GET_CAPS 247
#define SYS_DISPLAY_PRESENT 248
#define SYS_DISPLAY_WAIT 249
#define SYS_DISPLAY_GET_STATUS 250
#define SYS_SHM_UNMAP 251
#define SYS_DISPLAY_QUERY_CONNECTORS 252
#define SYS_DISPLAY_GET_MODES 253
#define SYS_DISPLAY_SET_MODE 254
#define SYS_DISPLAY_BUFFER_CREATE 255
#define SYS_DISPLAY_BUFFER_MAP 256
#define SYS_DISPLAY_BUFFER_DESTROY 257
#define SYS_DISPLAY_COMPOSE_SUBMIT 258
#define SYS_DISPLAY_EVENT_WAIT 259
#define SYS_DISPLAY_ATOMIC_COMMIT 260
#define SYS_DISPLAY_BUFFER_SET_WM_ACCESS 261
#define SYS_DISPLAY_SURFACE_IMPORT 262
#define SYS_SHM_GET_OWNER 263

#define SYS_SIGACTION 13
#define SYS_SIGPROCMASK 14
#define SYS_SIGRETURN 15
#define SYS_IOCTL 16
#define SYS_KILL 37
#define SYS_SIGPENDING 127
#define SYS_RT_SIGSUSPEND 130
#define SYS_TGKILL 234

/* Extended System Calls */
/* WAIT args: uaddr, expected val, timeout_ms (arg4) — 0 waits until a
 * wake or a signal, any other value returns -ETIMEDOUT (-110) on expiry.
 * Sub-tick timeouts round up to one timer tick. The kernel tracks at
 * most 16 concurrent timed waiters: beyond that the call returns
 * -ENOSPC (-28) instead of silently waiting forever.
 * WAKE args: uaddr, count — wakes up to `count` waiters parked on that
 * exact 32-bit word (matched by its physical address, so the same page
 * shared through different virtual addresses still matches); waiters
 * parked on other words of the same page are not woken. */
#define SYS_FUTEX 270
/* args: entry, arg, stack_top, flags (arg4), stack_lo (arg5),
 * stack_size (arg6). flags: THREAD_DETACHED (syscalls_ext.h) creates the
 * thread already detached — it is never waitable and self-reaps through
 * the kernel-zombie path on exit; unrecognised bits are ignored. The
 * recorded range is unmapped when the thread calls SYS_THREAD_EXIT;
 * 0/0 keeps the caller-managed stack of the original 3-arg form. */
#define SYS_THREAD_CREATE 271
#define SYS_EPOLL_CREATE 272
#define SYS_EPOLL_CTL 273
#define SYS_EPOLL_WAIT 274
#define SYS_MPROTECT 275
#define SYS_MEMFD_CREATE 276
#define SYS_FTRUNCATE 277
/* 278 is reserved: the WM-only SYS_FD_TRANSFER was replaced by SCM_RIGHTS. */
#define SYS_SYNC 280
#define SYS_LSEEK 281
#define SYS_SOUND_STREAM_OPEN 282
#define SYS_SOUND_STREAM_END 283
#define SYS_SOUND_STOP 284
#define SYS_SOUND_PAUSE 285
#define SYS_SOUND_RESUME 286
#define SYS_SOUND_STATUS 287
#define SYS_SOUND_VOLUME 288

/* Input device management (extended: return negative errno). */
#define SYS_INPUT_ENUM_DEVICES 289
#define SYS_INPUT_SET_POINTER_SPEED 290
#define SYS_INPUT_SET_REPEAT_RATE 291
#define SYS_INPUT_SET_DEVICE_ENABLED 292

/* Network status (extended: return negative errno). */
#define SYS_NET_STATUS 293
#define SYS_PING 295
#define SYS_NET_RENEW 296

/* Threads (extended: return negative errno). */
#define SYS_THREAD_EXIT 297
#define SYS_THREAD_DETACH 298

/* Threads: join a thread created by the caller and collect its 64-bit exit
 * value (SYS_THREAD_EXIT's argument). */
#define SYS_THREAD_JOIN 302
#define SYS_GETPPID 303

/* Wall clock (extended: return negative errno). SYS_GETTIME (201) returns
 * local time: RTC + NTP offset + display zone. SET_TIME disciplines the UTC
 * offset from an NTP epoch (seconds since 1970, accepted range 2000..2100);
 * SET_TIMEZONE sets the display zone offset in minutes (-840..840);
 * GET_UTC_EPOCH returns the current UTC epoch with no display zone. */
#define SYS_SET_TIME 299
#define SYS_SET_TIMEZONE 300
#define SYS_GET_UTC_EPOCH 301

/* Futex Opcodes (FUTEX_WAKE's count is literal: 0 wakes no waiter). */
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

/* Epoll Operations & Event Flags */
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_MOD 2
#define EPOLL_CTL_DEL 3

#define EPOLLIN (1u << 0)
#define EPOLLOUT (1u << 1)
#define EPOLLERR (1u << 2)
#define EPOLLHUP (1u << 3)
#define EPOLLET (1u << 31)

typedef union epoll_data
{
    void *ptr;
    int fd;
    uint32_t u32;
    uint64_t u64;
} epoll_data_t;

struct epoll_event
{
    uint32_t events;
    epoll_data_t data;
};

/* Memory Protection Flags */
#define PROT_NONE 0x0
#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define PROT_EXEC 0x4
