#pragma once
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/types.h>
#include <uapi/fcntl.h>
#include <uapi/stat.h>

// A function that never returns, in C and in C++.
#ifdef __cplusplus
#define __LIBC_NORETURN [[noreturn]]
#else
#define __LIBC_NORETURN _Noreturn
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The standard descriptors every process starts with. */
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* ---- Processes ---------------------------------------------------------- */

__LIBC_NORETURN void exit(int status);
__LIBC_NORETURN void _exit(int status);
pid_t fork(void);
/* POSIX permits vfork to be equivalent to fork. uniOS uses independent
 * address spaces and does not suspend the parent until exec. */
pid_t vfork(void);
uid_t getuid(void);
uid_t geteuid(void);
char *getlogin(void);
// There is one uid per thread group: real, effective and saved are the same.
int setuid(uid_t uid);
gid_t getgid(void);
gid_t getegid(void);
/* uniOS has a primary gid but no supplementary group list. */
int getgroups(int size, gid_t list[]);

/* exec replaces the process image. The new program starts with argv, and
 * with envp (execve) or the caller's environ. On failure they return -1
 * and set errno. */
extern char **environ;
int execve(const char *path, char *const argv[], char *const envp[]);
int execv(const char *path, char *const argv[]);
int execvp(const char *file, char *const argv[]);
int execl(const char *path, const char *arg, ...);
int execlp(const char *file, const char *arg, ...);
pid_t getpid(void);
pid_t gettid(void);
pid_t getppid(void);
/* Process groups and sessions: a fork inherits both; setsid starts a session
 * (a process group leader may not), setpgid moves the caller or a child of it
 * that has not exec'd yet into a group of the caller's session. A pid of 0
 * names the caller. */
int setpgid(pid_t pid, pid_t pgid);
pid_t getpgid(pid_t pid);
pid_t getpgrp(void);
pid_t setsid(void);
pid_t getsid(pid_t pid);
/* Status encoding and WUNTRACED-style options: see <sys/wait.h>. Blocking
 * waits fail with EINTR when a signal is delivered; retry the wait after
 * the handler runs. */
pid_t waitpid(pid_t pid, int *status, int options);
pid_t wait(int *status);
int kill(pid_t pid, int sig);
unsigned int alarm(unsigned int seconds);
unsigned int sleep(unsigned int seconds);
int usleep(useconds_t usec);
int pause(void);
int sched_yield(void);
void yield(void); // older name of sched_yield

/* ---- Descriptors and files ---------------------------------------------- */

ssize_t read(int fd, void *buf, size_t count);
ssize_t write(int fd, const void *buf, size_t count);
ssize_t pread(int fd, void *buf, size_t count, off_t offset);
ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset);
int open(const char *pathname, int flags, ...);
int access(const char *pathname, int mode);
/* AT_FDCWD with flags 0 or AT_EACCESS is supported. Other directory
 * descriptors fail explicitly instead of being silently ignored. */
int faccessat(int dirfd, const char *pathname, int mode, int flags);
int close(int fd);
int dup(int oldfd);
int dup2(int oldfd, int newfd);
int fcntl(int fd, int cmd, ...);
int pipe(int pipefd[2]);
off_t lseek(int fd, off_t offset, int whence);
int ftruncate(int fd, off_t length);
int truncate(const char *path, off_t length);
int chdir(const char *path);
char *getcwd(char *buf, size_t size);
ssize_t getdents64(int fd, void *dirp, size_t count);
int isatty(int fd);

#define _SC_CLK_TCK 2
#define _SC_OPEN_MAX 4
long sysconf(int name);

int waitpid_nohang(int pid, int *status);
int mkdir(const char *pathname, mode_t mode);
int unlink(const char *pathname);
int rmdir(const char *pathname);
int rename(const char *oldpath, const char *newpath);
int link(const char *oldpath, const char *newpath);
int symlink(const char *target, const char *linkpath);
ssize_t readlink(const char *path, char *buf, size_t bufsiz);
#include <uapi/display.h>
#include <uapi/fs.h>
#include <uapi/input.h>
int fstat(int fd, struct stat *buf);
int get_volumes(struct VolumeInfo *out, size_t max_count);
int get_storage_mode(void);
int set_storage_mode(int mode);
int input_enum_devices(InputDeviceInfo *out, size_t max_count);
int input_set_pointer_speed(uint32_t multiplier);
int input_set_repeat_rate(uint32_t delay_ms, uint32_t rate_ms);
int input_set_device_enabled(uint32_t id, int enabled);
#include <uapi/event.h>
#include <uapi/sysinfo.h>
int get_procs(struct ProcessInfo *out, size_t max_count);
int get_time(struct SysTime *time);
/* Wall clock: get_time returns local time (RTC + NTP offset + display zone).
 * set_time disciplines UTC from an NTP epoch (seconds, 2000..2100);
 * set_timezone sets the display zone offset in minutes (-840..840);
 * get_utc_epoch returns UTC seconds without the display zone. */
int set_time(uint64_t utc_epoch);
int set_timezone(int32_t offset_minutes);
uint64_t get_utc_epoch(void);
uint64_t get_uptime(void);
uint64_t get_ticks(void);
uint64_t get_tsc_freq(void);
/* Raw timestamp counter: a smooth sub-tick timebase for animation (the clock
 * dial). get_tsc_freq returns its frequency in MHz, 0 when unavailable. */
static inline uint64_t get_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)lo | ((uint64_t)hi << 32);
}
ssize_t getrandom(void *buf, size_t len);
void sleep_ms(uint32_t ms);
void sleep_until_ticks(uint64_t deadline_ticks);
int get_meminfo(struct MemInfo *info);
int get_sysinfo(struct SystemProfile *info);

int fb_info(uint32_t *info);
void *fb_mmap(void);
void fb_flush(void);
void fb_blit(const void *buffer, uint32_t size);
void fb_blit_rect(const void *buffer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t stride);
int display_get_caps(struct DisplayCaps *caps);
int display_get_status(struct DisplayStatus *status);
int display_query_connectors(struct DisplayConnectorInfo *out, size_t max_count);
int display_get_modes(uint32_t connector_id, struct DisplayMode *out, size_t max_count);
int display_set_mode(const struct DisplayMode *mode);
int display_atomic_commit(const struct DisplayAtomicRequest *request);
int display_buffer_create(struct DisplayBufferCreate *request);
int display_buffer_map(struct DisplayBufferMap *request);
int display_buffer_destroy(DisplayBufferHandle handle);
/* Positive u32 present sequence, 0 if not submitted, or a negative syscall error. */
int64_t display_present(const struct DisplayPresentRequest *req);
int64_t display_compose_submit(const struct DisplayComposeRequest *req);
uint32_t display_wait(void);
int display_wait_event(struct DisplayEvent *event);
int display_wait_event_timeout_ms(struct DisplayEvent *event, uint32_t timeout_ms);
int display_poll_event(struct DisplayEvent *event);
int get_event(struct Event *ev);
int wait_event(struct Event *ev);
int poll_event(struct Event *ev);
#include <uapi/sound.h>
void sound_play(const char *path);
// In streaming mode (after sound_stream_open) this blocks until every byte is
// queued and returns the byte count; otherwise it plays a whole PCM buffer.
// Negative return = error.
int64_t sound_write(const void *data, uint32_t size);
void sound_config(uint32_t sample_rate, uint8_t channels, uint8_t bits_per_sample);
int sound_stream_open(uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample);
void sound_stream_end(void);
void sound_stop(void);
void sound_pause(void);
void sound_resume(void);
int sound_status(struct sound_status *out);
int sound_volume(uint32_t level);

/* ---- Memory, events, threads (kernel -errno convention for the raw calls) -- */

/* epoll_create/ctl/wait: <sys/epoll.h> */
int mprotect(void *addr, size_t len, int prot);
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int munmap(void *addr, size_t length);
int memfd_create(const char *name, unsigned int flags);
/* Raw futex calls answer -errno. */
int futex(volatile uint32_t *uaddr, int op, uint32_t val);
/* Timed FUTEX_WAIT: parks unless *uaddr != expected; timeout_ms of 0 waits
 * forever, expiry returns -110 (ETIMEDOUT), a full kernel timed-wait table
 * returns -28 (ENOSPC), a pending fatal signal kills the wait and returns
 * -4 (EINTR). */
int futex_wait_timeout(volatile uint32_t *uaddr, uint32_t expected, uint64_t timeout_ms);
/* Raw thread creation with a caller-managed stack; answers -errno. */
int thread_create(void (*fn)(void), void *arg, void *stack_addr);
void sync(void);

#ifdef __cplusplus
}
#endif
