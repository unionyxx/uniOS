#include <errno.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <uapi/syscalls.h>
#include <utime.h>

#include "err.h"
#include "syscall.h"

int truncate(const char *path, off_t length)
{
    return ret_int((int64_t)syscall2(SYS_TRUNCATE, (uint64_t)path, (uint64_t)length));
}

int chmod(const char *path, mode_t mode)
{
    return ret_int((int64_t)syscall2(SYS_CHMOD, (uint64_t)path, (uint64_t)mode));
}

int fchmod(int fd, mode_t mode)
{
    return ret_int((int64_t)syscall2(SYS_FCHMOD, (uint64_t)(int64_t)fd, (uint64_t)mode));
}

int chown(const char *path, uid_t owner, gid_t group)
{
    return ret_int((int64_t)syscall3(SYS_CHOWN, (uint64_t)path, (uint64_t)owner, (uint64_t)group));
}

int fchown(int fd, uid_t owner, gid_t group)
{
    return ret_int((int64_t)syscall3(SYS_FCHOWN, (uint64_t)(int64_t)fd, (uint64_t)owner, (uint64_t)group));
}

int lchown(const char *path, uid_t owner, gid_t group)
{
    return chown(path, owner, group);
}

int utimensat(int dirfd, const char *path, const struct timespec times[2], int flags)
{
    // Relative non-AT_FDCWD resolution is not implemented. An absolute path
    // ignores dirfd as required, including when the caller passes an invalid
    // descriptor for it.
    if (dirfd != AT_FDCWD && (!path || path[0] != '/')) {
        errno = ENOTSUP;
        return -1;
    }
    if (flags & ~AT_SYMLINK_NOFOLLOW) {
        errno = EINVAL;
        return -1;
    }
    return ret_int((int64_t)syscall3(SYS_UTIMENSAT, (uint64_t)path, (uint64_t)times, (uint64_t)(int64_t)flags));
}

int futimens(int fd, const struct timespec times[2])
{
    return ret_int((int64_t)syscall2(SYS_FUTIMENS, (uint64_t)(int64_t)fd, (uint64_t)times));
}

int utime(const char *path, const struct utimbuf *times)
{
    struct timespec converted[2];
    if (times) {
        converted[0].tv_sec = times->actime;
        converted[0].tv_nsec = 0;
        converted[1].tv_sec = times->modtime;
        converted[1].tv_nsec = 0;
    }
    return utimensat(AT_FDCWD, path, times ? converted : NULL, 0);
}

int utimes(const char *path, const struct timeval times[2])
{
    struct timespec converted[2];
    if (times && (times[0].tv_usec < 0 || times[0].tv_usec >= 1000000L || times[1].tv_usec < 0 ||
                  times[1].tv_usec >= 1000000L)) {
        errno = EINVAL;
        return -1;
    }
    if (times) {
        converted[0].tv_sec = times[0].tv_sec;
        converted[0].tv_nsec = (long)times[0].tv_usec * 1000L;
        converted[1].tv_sec = times[1].tv_sec;
        converted[1].tv_nsec = (long)times[1].tv_usec * 1000L;
    }
    return utimensat(AT_FDCWD, path, times ? converted : NULL, 0);
}
