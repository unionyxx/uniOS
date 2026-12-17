#include "unistd.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <uapi/dirent.h>
#include <uapi/fcntl.h>
#include <uapi/fs.h>
#include <uapi/stat.h>
#include <uapi/syscalls.h>

#include "err.h"
#include "stdio.h"
#include "stdlib.h"
#include "syscall.h"

__LIBC_NORETURN void exit(int status)
{
    (void)fflush(NULL);
    syscall1(SYS_EXIT, (uint64_t)status);
    while (1)
        ; // Should never reach here
}

__LIBC_NORETURN void _exit(int status)
{
    syscall1(SYS_EXIT, (uint64_t)status);
    while (1)
        ;
}

ssize_t write(int fd, const void *buf, size_t count)
{
    return ret_i64((int64_t)syscall3(SYS_WRITE, (uint64_t)fd, (uint64_t)buf, count));
}

ssize_t read(int fd, void *buf, size_t count)
{
    return ret_i64((int64_t)syscall3(SYS_READ, (uint64_t)fd, (uint64_t)buf, count));
}

ssize_t readv(int fd, const struct iovec *iov, int iovcnt)
{
    return ret_i64((int64_t)syscall3(SYS_READV, (uint64_t)fd, (uint64_t)iov, (uint64_t)iovcnt));
}

ssize_t writev(int fd, const struct iovec *iov, int iovcnt)
{
    return ret_i64((int64_t)syscall3(SYS_WRITEV, (uint64_t)fd, (uint64_t)iov, (uint64_t)iovcnt));
}

ssize_t pread(int fd, void *buf, size_t count, off_t offset)
{
    return ret_i64((int64_t)syscall4(SYS_PREAD64, (uint64_t)fd, (uint64_t)buf, count, (uint64_t)offset));
}

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset)
{
    return ret_i64((int64_t)syscall4(SYS_PWRITE64, (uint64_t)fd, (uint64_t)buf, count, (uint64_t)offset));
}

int open(const char *pathname, int flags, ...)
{
    // The mode argument exists only with O_CREAT (and O_TMPFILE); reading it
    // unconditionally would consume a nonexistent variadic argument.
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return ret_int((int64_t)syscall3(SYS_OPEN, (uint64_t)pathname, (uint64_t)flags, (uint64_t)mode));
}

int access(const char *pathname, int mode)
{
    return ret_int((int64_t)syscall2(SYS_ACCESS, (uint64_t)pathname, (uint64_t)(int64_t)mode));
}

int faccessat(int dirfd, const char *pathname, int mode, int flags)
{
    if ((flags & ~AT_EACCESS) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (dirfd != AT_FDCWD && pathname && pathname[0] != '/') {
        errno = ENOTSUP;
        return -1;
    }
    return access(pathname, mode);
}

int close(int fd)
{
    return ret_int((int64_t)syscall1(SYS_CLOSE, (uint64_t)fd));
}

int dup(int oldfd)
{
    return ret_int((int64_t)syscall1(SYS_DUP, (uint64_t)oldfd));
}

int dup2(int oldfd, int newfd)
{
    return ret_int((int64_t)syscall2(SYS_DUP2, (uint64_t)oldfd, (uint64_t)newfd));
}

int fcntl(int fd, int cmd, ...)
{
    uint64_t arg = 0;
    // F_DUPFD, F_DUPFD_CLOEXEC, F_SETFD and F_SETFL take an int; F_GETFD,
    // F_GETFL and unknown commands take none.
    if (cmd != F_GETFD && cmd != F_GETFL) {
        va_list ap;
        va_start(ap, cmd);
        arg = (uint64_t)va_arg(ap, int);
        va_end(ap);
    }
    return ret_int((int64_t)syscall3(SYS_FCNTL, (uint64_t)fd, (uint64_t)cmd, arg));
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    return ret_int((int64_t)syscall3(SYS_POLL, (uint64_t)fds, (uint64_t)nfds, (uint64_t)(int64_t)timeout));
}

int pipe(int pipefd[2])
{
    return ret_int((int64_t)syscall1(SYS_PIPE, (uint64_t)pipefd));
}

off_t lseek(int fd, off_t offset, int whence)
{
    return ret_i64((int64_t)syscall3(SYS_LSEEK, (uint64_t)fd, (uint64_t)offset, (uint64_t)whence));
}

ssize_t getdents64(int fd, void *dirp, size_t count)
{
    return ret_i64((int64_t)syscall3(SYS_GETDENTS64, (uint64_t)fd, (uint64_t)dirp, count));
}

int ftruncate(int fd, off_t length)
{
    return ret_int((int64_t)syscall2(SYS_FTRUNCATE, (uint64_t)fd, (uint64_t)length));
}

int chdir(const char *path)
{
    return ret_int((int64_t)syscall1(SYS_CHDIR, (uint64_t)path));
}

// With a null buffer, use the common allocating getcwd extension: size zero
// chooses the needed capacity, while a nonzero size is still checked by the
// kernel. The caller owns the returned buffer. The kernel's size query is
// used only for allocation and is never returned as a pointer.
char *getcwd(char *buf, size_t size)
{
    if (!buf) {
        const int64_t needed = (int64_t)syscall2(SYS_GETCWD, 0, 0);
        if (needed < 0) {
            errno = (int)-needed;
            return NULL;
        }
        const size_t capacity = size ? size : (size_t)needed;
        char *allocated = malloc(capacity);
        if (!allocated) {
            errno = ENOMEM;
            return NULL;
        }
        const int64_t result = (int64_t)syscall2(SYS_GETCWD, (uint64_t)allocated, capacity);
        if (result < 0) {
            const int error = (int)-result;
            free(allocated);
            errno = error;
            return NULL;
        }
        return allocated;
    }
    int64_t res = (int64_t)syscall2(SYS_GETCWD, (uint64_t)buf, size);
    if (res < 0) {
        errno = (int)-res;
        return NULL;
    }
    return buf;
}

extern void __libc_malloc_fork_child(void);

int fork(void)
{
    const int pid = ret_int((int64_t)syscall1(SYS_FORK, 0));
    if (pid == 0)
        __libc_malloc_fork_child();
    return pid;
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    return ret_int((int64_t)syscall3(SYS_EXEC, (uint64_t)path, (uint64_t)argv, (uint64_t)envp));
}

int execv(const char *path, char *const argv[])
{
    return execve(path, argv, environ);
}

int execvp(const char *file, char *const argv[])
{
    if (!file || !*file) {
        errno = ENOENT;
        return -1;
    }
    if (strchr(file, '/'))
        return execv(file, argv);

    // Search the PATH directories in order; an empty entry (or a missing
    // PATH, which defaults to the same list) means the working directory.
    const char *path = getenv("PATH");
    if (!path)
        path = "/bin:/usr/bin";
    char full[4096];
    const char *dir = path;
    int saved_errno = ENOENT;
    for (;;) {
        const char *end = strchr(dir, ':');
        const size_t len = end ? (size_t)(end - dir) : strlen(dir);
        int written;
        if (len == 0)
            written = snprintf(full, sizeof(full), "%s", file);
        else
            written = snprintf(full, sizeof(full), "%.*s/%s", (int)len, dir, file);
        if (written < 0 || (size_t)written >= sizeof(full)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        execv(full, argv);
        // Keep looking past a missing or unusable candidate; anything
        // else (a valid file that is not an executable, no memory...)
        // is the answer.
        if (errno != ENOENT && errno != EACCES && errno != ENOTDIR)
            return -1;
        if (errno != ENOENT)
            saved_errno = errno;
        if (!end)
            break;
        dir = end + 1;
    }
    errno = saved_errno;
    return -1;
}

// execl and execlp build argv from their variable argument list.
#define EXECL_MAX_ARGS 256

static int execv_list(int use_path, const char *file, const char *arg, va_list ap)
{
    char *argv[EXECL_MAX_ARGS + 1];
    size_t count = 0;
    for (const char *a = arg; a; a = va_arg(ap, const char *)) {
        if (count == EXECL_MAX_ARGS) {
            errno = E2BIG;
            va_end(ap);
            return -1;
        }
        argv[count++] = (char *)a;
    }
    argv[count] = NULL;
    va_end(ap);
    return use_path ? execvp(file, argv) : execv(file, argv);
}

int execl(const char *path, const char *arg, ...)
{
    va_list ap;
    va_start(ap, arg);
    return execv_list(0, path, arg, ap);
}

int execlp(const char *file, const char *arg, ...)
{
    va_list ap;
    va_start(ap, arg);
    return execv_list(1, file, arg, ap);
}

pid_t vfork(void)
{
    return fork();
}

uid_t getuid(void)
{
    return (uid_t)syscall0(SYS_GETUID);
}

uid_t geteuid(void)
{
    return getuid();
}

gid_t getgid(void)
{
    return (gid_t)syscall0(SYS_GETGID);
}

gid_t getegid(void)
{
    return getgid();
}

// Replaces the thread group's single uid. Root may choose any uid; any other
// group fails with EPERM, so dropping to another uid is permanent.
int setuid(uid_t uid)
{
    return ret_int((int64_t)syscall1(SYS_SETUID, (uint64_t)uid));
}

int getgroups(int size, gid_t list[])
{
    if (size < 0 || (size != 0 && !list)) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

long sysconf(int name)
{
    switch (name) {
        case _SC_CLK_TCK: {
            const unsigned long ticks = getauxval(AT_CLKTCK);
            if (ticks != 0 && ticks <= INT64_MAX)
                return (long)ticks;
            errno = ENOSYS;
            return -1;
        }
        case _SC_OPEN_MAX:
            return OPEN_MAX;
        default:
            errno = EINVAL;
            return -1;
    }
}

pid_t getpid(void)
{
    return (pid_t)syscall0(SYS_GETPID);
}

pid_t gettid(void)
{
    return (pid_t)syscall0(SYS_GETTID);
}

int setpgid(pid_t pid, pid_t pgid)
{
    return ret_int((int64_t)syscall2(SYS_SETPGID, (uint64_t)(int64_t)pid, (uint64_t)(int64_t)pgid));
}

pid_t getpgid(pid_t pid)
{
    return (pid_t)ret_int((int64_t)syscall1(SYS_GETPGID, (uint64_t)(int64_t)pid));
}

pid_t getpgrp(void)
{
    return (pid_t)ret_int((int64_t)syscall0(SYS_GETPGRP));
}

pid_t setsid(void)
{
    return (pid_t)ret_int((int64_t)syscall0(SYS_SETSID));
}

pid_t getsid(pid_t pid)
{
    return (pid_t)ret_int((int64_t)syscall1(SYS_GETSID, (uint64_t)(int64_t)pid));
}

pid_t getppid(void)
{
    return (pid_t)ret_int((int64_t)syscall0(SYS_GETPPID));
}

pid_t waitpid(pid_t pid, int *status, int options)
{
    return ret_int((int64_t)syscall3(SYS_WAIT4, (uint64_t)(int64_t)pid, (uint64_t)status, (uint64_t)options));
}

int waitpid_nohang(int pid, int *status)
{
    return waitpid(pid, status, WNOHANG);
}

int mkdir(const char *pathname, mode_t mode)
{
    return ret_int((int64_t)syscall2(SYS_MKDIR, (uint64_t)pathname, (uint64_t)mode));
}

mode_t umask(mode_t mask)
{
    return (mode_t)syscall1(SYS_UMASK, mask);
}

int creat(const char *pathname, mode_t mode)
{
    return open(pathname, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int unlink(const char *pathname)
{
    return ret_int((int64_t)syscall1(SYS_UNLINK, (uint64_t)pathname));
}

int rmdir(const char *pathname)
{
    return ret_int((int64_t)syscall1(SYS_RMDIR, (uint64_t)pathname));
}

int rename(const char *oldpath, const char *newpath)
{
    return ret_int((int64_t)syscall2(SYS_RENAME, (uint64_t)oldpath, (uint64_t)newpath));
}

int sched_yield(void)
{
    return (int)syscall1(SYS_YIELD, 0);
}

void yield(void)
{
    sched_yield();
}

pid_t wait(int *status)
{
    return waitpid(-1, status, 0);
}

pid_t wait3(int *status, int options, struct rusage *rusage)
{
    if (rusage) {
        errno = ENOTSUP;
        return -1;
    }
    return waitpid(-1, status, options);
}

int stat(const char *path, struct stat *buf)
{
    return ret_int((int64_t)syscall2(SYS_STAT, (uint64_t)path, (uint64_t)buf));
}

int lstat(const char *path, struct stat *buf)
{
    return ret_int((int64_t)syscall2(SYS_LSTAT, (uint64_t)path, (uint64_t)buf));
}

int fstat(int fd, struct stat *buf)
{
    return ret_int((int64_t)syscall2(SYS_FSTAT, (uint64_t)fd, (uint64_t)buf));
}

int get_volumes(struct VolumeInfo *out, size_t max_count)
{
    return ret_int((int64_t)syscall2(SYS_GETVOLUMES, (uint64_t)out, (uint64_t)max_count));
}

int get_storage_mode(void)
{
    return (int)syscall1(SYS_STORAGE_GET_MODE, 0);
}

int set_storage_mode(int mode)
{
    return ret_int((int64_t)syscall1(SYS_STORAGE_SET_MODE, (uint64_t)mode));
}

int input_enum_devices(InputDeviceInfo *out, size_t max_count)
{
    return ret_int((int64_t)syscall2(SYS_INPUT_ENUM_DEVICES, (uint64_t)out, (uint64_t)max_count));
}

int input_set_pointer_speed(uint32_t multiplier)
{
    return ret_int((int64_t)syscall1(SYS_INPUT_SET_POINTER_SPEED, (uint64_t)multiplier));
}

int input_set_repeat_rate(uint32_t delay_ms, uint32_t rate_ms)
{
    return ret_int((int64_t)syscall2(SYS_INPUT_SET_REPEAT_RATE, (uint64_t)delay_ms, (uint64_t)rate_ms));
}

int input_set_device_enabled(uint32_t id, int enabled)
{
    return ret_int((int64_t)syscall2(SYS_INPUT_SET_DEVICE_ENABLED, (uint64_t)id, (uint64_t)enabled));
}

int get_time(struct SysTime *time)
{
    return ret_int((int64_t)syscall1(SYS_GETTIME, (uint64_t)time));
}

int set_time(uint64_t utc_epoch)
{
    return ret_int((int64_t)syscall1(SYS_SET_TIME, utc_epoch));
}

int set_timezone(int32_t offset_minutes)
{
    return ret_int((int64_t)syscall1(SYS_SET_TIMEZONE, (uint64_t)(int64_t)offset_minutes));
}

uint64_t get_utc_epoch(void)
{
    return syscall1(SYS_GET_UTC_EPOCH, 0);
}

uint64_t get_uptime(void)
{
    return syscall1(SYS_GETUPTIME, 0);
}

uint64_t get_ticks(void)
{
    return syscall1(SYS_GET_TICKS, 0);
}

void sleep_ms(uint32_t ms)
{
    syscall1(SYS_SLEEP_MS, (uint64_t)ms);
}

void sleep_until_ticks(uint64_t deadline_ticks)
{
    uint64_t now = get_ticks();
    if (deadline_ticks > now)
        syscall1(SYS_SLEEP_MS, deadline_ticks - now);
}

int get_procs(struct ProcessInfo *out, size_t max_count)
{
    return ret_int((int64_t)syscall2(SYS_GETPROCS, (uint64_t)out, (uint64_t)max_count));
}

int get_meminfo(struct MemInfo *info)
{
    return ret_int((int64_t)syscall1(SYS_GETMEMINFO, (uint64_t)info));
}

int get_sysinfo(struct SystemProfile *info)
{
    return ret_int((int64_t)syscall1(SYS_GETSYSINFO, (uint64_t)info));
}

int fb_info(uint32_t *info)
{
    return ret_int((int64_t)syscall1(SYS_FB_INFO, (uint64_t)info));
}

void *fb_mmap(void)
{
    return (void *)syscall1(SYS_FB_MMAP, 0);
}

void fb_flush(void)
{
    syscall1(SYS_FB_FLUSH, 0);
}

void fb_blit(const void *buffer, uint32_t size)
{
    syscall2(SYS_FB_BLIT, (uint64_t)buffer, (uint64_t)size);
}

void fb_blit_rect(const void *buffer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t stride)
{
    syscall6(SYS_FB_BLIT_RECT, (uint64_t)buffer, (uint64_t)x, (uint64_t)y, (uint64_t)w, (uint64_t)h, (uint64_t)stride);
}

int display_get_caps(struct DisplayCaps *caps)
{
    return ret_int((int64_t)syscall1(SYS_DISPLAY_GET_CAPS, (uint64_t)caps));
}

int display_get_status(struct DisplayStatus *status)
{
    return ret_int((int64_t)syscall1(SYS_DISPLAY_GET_STATUS, (uint64_t)status));
}

int display_query_connectors(struct DisplayConnectorInfo *out, size_t max_count)
{
    return ret_int((int64_t)syscall2(SYS_DISPLAY_QUERY_CONNECTORS, (uint64_t)out, (uint64_t)max_count));
}

int display_get_modes(uint32_t connector_id, struct DisplayMode *out, size_t max_count)
{
    return ret_int(
        (int64_t)syscall3(SYS_DISPLAY_GET_MODES, (uint64_t)connector_id, (uint64_t)out, (uint64_t)max_count));
}

int display_set_mode(const struct DisplayMode *mode)
{
    return ret_int((int64_t)syscall1(SYS_DISPLAY_SET_MODE, (uint64_t)mode));
}

int display_atomic_commit(const struct DisplayAtomicRequest *request)
{
    return ret_int((int64_t)syscall1(SYS_DISPLAY_ATOMIC_COMMIT, (uint64_t)request));
}

int display_buffer_create(struct DisplayBufferCreate *request)
{
    return ret_int((int64_t)syscall1(SYS_DISPLAY_BUFFER_CREATE, (uint64_t)request));
}

int display_buffer_map(struct DisplayBufferMap *request)
{
    return ret_int((int64_t)syscall1(SYS_DISPLAY_BUFFER_MAP, (uint64_t)request));
}

int display_buffer_destroy(DisplayBufferHandle handle)
{
    return ret_int((int64_t)syscall1(SYS_DISPLAY_BUFFER_DESTROY, (uint64_t)handle));
}

int64_t display_present(const struct DisplayPresentRequest *req)
{
    return (int64_t)syscall1(SYS_DISPLAY_PRESENT, (uint64_t)req);
}

int64_t display_compose_submit(const struct DisplayComposeRequest *req)
{
    return (int64_t)syscall1(SYS_DISPLAY_COMPOSE_SUBMIT, (uint64_t)req);
}

uint32_t display_wait(void)
{
    return (uint32_t)syscall1(SYS_DISPLAY_WAIT, 0);
}

int display_wait_event(struct DisplayEvent *event)
{
    return ret_int((int64_t)syscall2(SYS_DISPLAY_EVENT_WAIT, (uint64_t)event, (uint64_t)-1));
}

int display_wait_event_timeout_ms(struct DisplayEvent *event, uint32_t timeout_ms)
{
    if (timeout_ms == 0)
        timeout_ms = 1;
    return ret_int((int64_t)syscall2(SYS_DISPLAY_EVENT_WAIT, (uint64_t)event, (uint64_t)timeout_ms));
}

int display_poll_event(struct DisplayEvent *event)
{
    return ret_int((int64_t)syscall2(SYS_DISPLAY_EVENT_WAIT, (uint64_t)event, 0));
}

uint64_t get_tsc_freq(void)
{
    return syscall1(SYS_GET_TSC_FREQ, 0);
}

ssize_t getrandom(void *buf, size_t len)
{
    return ret_i64((int64_t)syscall2(SYS_GETRANDOM, (uint64_t)buf, (uint64_t)len));
}

int get_event(struct Event *ev)
{
    return poll_event(ev);
}

int wait_event(struct Event *ev)
{
    return ret_int((int64_t)syscall2(SYS_GET_EVENT, (uint64_t)ev, 1));
}

int poll_event(struct Event *ev)
{
    return ret_int((int64_t)syscall2(SYS_GET_EVENT, (uint64_t)ev, 0));
}

void sound_play(const char *path)
{
    syscall1(SYS_SOUND_PLAY, (uint64_t)path);
}

int64_t sound_write(const void *data, uint32_t size)
{
    return ret_i64((int64_t)syscall2(SYS_SOUND_WRITE, (uint64_t)data, (uint64_t)size));
}

void sound_config(uint32_t sample_rate, uint8_t channels, uint8_t bits_per_sample)
{
    syscall3(SYS_SOUND_CONFIG, (uint64_t)sample_rate, (uint64_t)channels, (uint64_t)bits_per_sample);
}

int sound_stream_open(uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample)
{
    return ret_int(
        (int64_t)syscall3(SYS_SOUND_STREAM_OPEN, (uint64_t)sample_rate, (uint64_t)channels, (uint64_t)bits_per_sample));
}

void sound_stream_end(void)
{
    syscall0(SYS_SOUND_STREAM_END);
}

void sound_stop(void)
{
    syscall0(SYS_SOUND_STOP);
}

void sound_pause(void)
{
    syscall0(SYS_SOUND_PAUSE);
}

void sound_resume(void)
{
    syscall0(SYS_SOUND_RESUME);
}

int sound_status(struct sound_status *out)
{
    return ret_int((int64_t)syscall1(SYS_SOUND_STATUS, (uint64_t)out));
}

int sound_volume(uint32_t level)
{
    return ret_int((int64_t)syscall1(SYS_SOUND_VOLUME, (uint64_t)level));
}

int kill(pid_t pid, int sig)
{
    return ret_int((int64_t)syscall2(SYS_KILL, (uint64_t)(int64_t)pid, (uint64_t)sig));
}

int epoll_create(int size)
{
    return ret_int((int64_t)syscall1(SYS_EPOLL_CREATE, (uint64_t)size));
}

int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
    return ret_int((int64_t)syscall4(SYS_EPOLL_CTL, (uint64_t)epfd, (uint64_t)op, (uint64_t)fd, (uint64_t)event));
}

int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout)
{
    return ret_int(
        (int64_t)syscall4(SYS_EPOLL_WAIT, (uint64_t)epfd, (uint64_t)events, (uint64_t)maxevents, (uint64_t)timeout));
}

int mprotect(void *addr, size_t len, int prot)
{
    return ret_int((int64_t)syscall3(SYS_MPROTECT, (uint64_t)addr, (uint64_t)len, (uint64_t)prot));
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    uint64_t res = syscall6(SYS_MMAP, (uint64_t)addr, (uint64_t)length, (uint64_t)prot, (uint64_t)flags,
                            (uint64_t)(int64_t)fd, (uint64_t)offset);
    if (is_err(res)) {
        errno = -(int)(int64_t)res;
        return MAP_FAILED;
    }
    return (void *)res;
}

int munmap(void *addr, size_t length)
{
    return ret_int((int64_t)syscall2(SYS_MUNMAP, (uint64_t)addr, (uint64_t)length));
}

int memfd_create(const char *name, unsigned int flags)
{
    return ret_int((int64_t)syscall2(SYS_MEMFD_CREATE, (uint64_t)name, (uint64_t)flags));
}

// Raw futex and thread-creation entry points: they answer -errno (the
// pthread layer turns that into its own error codes).
int futex(volatile uint32_t *uaddr, int op, uint32_t val)
{
    /* arg4 must be explicit: syscall3 does not zero r10, and the kernel
     * reads it as the FUTEX_WAIT timeout - register garbage would arm a
     * random deadline. 0 = wait forever. */
    return (int)syscall4(SYS_FUTEX, (uint64_t)uaddr, (uint64_t)op, (uint64_t)val, 0);
}

int futex_wait_timeout(volatile uint32_t *uaddr, uint32_t expected, uint64_t timeout_ms)
{
    return (int)syscall4(SYS_FUTEX, (uint64_t)uaddr, (uint64_t)FUTEX_WAIT, (uint64_t)expected, timeout_ms);
}

int thread_create(void (*fn)(void), void *arg, void *stack_addr)
{
    /* Caller-managed stack: no recorded range is passed, so the mapping
     * outlives the thread (SYS_THREAD_EXIT unmaps recorded ranges only).
     * syscall4 would leave the range args as register garbage. */
    return (int)syscall6(SYS_THREAD_CREATE, (uint64_t)fn, (uint64_t)arg, (uint64_t)stack_addr, 0, 0, 0);
}

void sync(void)
{
    syscall0(SYS_SYNC);
}
