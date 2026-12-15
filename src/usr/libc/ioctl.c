#include <stdarg.h>
#include <sys/ioctl.h>
#include <uapi/syscalls.h>
#include <uapi/termios.h>

#include "err.h"
#include "syscall.h"
#include "unistd.h"

int ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    va_start(args, request);
    void *arg = va_arg(args, void *);
    va_end(args);
    return ret_int((int64_t)syscall3(SYS_IOCTL, (uint64_t)fd, request, (uint64_t)arg));
}

int isatty(int fd)
{
    struct termios tio;
    return ioctl(fd, TCGETS, &tio) == 0;
}
