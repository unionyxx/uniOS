#include <uapi/syscalls.h>
#include <unistd.h>

#include "err.h"
#include "syscall.h"

int link(const char *oldpath, const char *newpath)
{
    return ret_int((int64_t)syscall2(SYS_LINK, (uint64_t)oldpath, (uint64_t)newpath));
}

int symlink(const char *target, const char *linkpath)
{
    return ret_int((int64_t)syscall2(SYS_SYMLINK, (uint64_t)target, (uint64_t)linkpath));
}

ssize_t readlink(const char *path, char *buf, size_t bufsiz)
{
    return ret_i64((int64_t)syscall3(SYS_READLINK, (uint64_t)path, (uint64_t)buf, bufsiz));
}
