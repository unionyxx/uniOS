#include <sys/statfs.h>
#include <uapi/syscalls.h>

#include "err.h"
#include "syscall.h"

int statfs(const char *path, struct statfs *buf)
{
    return ret_int((int64_t)syscall2(SYS_STATFS, (uint64_t)path, (uint64_t)buf));
}
