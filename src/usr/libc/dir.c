#include "dir.h"

#include <stdint.h>
#include <string.h>
#include <uapi/syscalls.h>

#include "syscall.h"
#include "unistd.h"

bool dir_open(Dir *d, const char *path)
{
    d->fd = open(path, O_RDONLY);
    d->name[0] = '\0';
    return d->fd >= 0;
}

bool dir_next(Dir *d)
{
    if (d->fd < 0)
        return false;
    while (syscall3(SYS_GETDENTS, (uint64_t)d->fd, (uint64_t)d->name, 0) == 0) {
        if (strcmp(d->name, ".") != 0 && strcmp(d->name, "..") != 0)
            return true;
    }
    return false;
}

void dir_close(Dir *d)
{
    if (d->fd >= 0) {
        close(d->fd);
        d->fd = -1;
    }
}
