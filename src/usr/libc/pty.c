#include "pty.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>

#include "unistd.h"

int posix_openpt(int flags)
{
    return open("/dev/ptmx", flags);
}

int getpt(void)
{
    return posix_openpt(O_RDWR);
}

int grantpt(int fd)
{
    int id = 0;
    return ioctl(fd, TIOCGPTN, &id);
}

int unlockpt(int fd)
{
    int unlock = 0;
    return ioctl(fd, TIOCSPTLCK, &unlock);
}

int ptsname_r(int fd, char *buf, unsigned int buflen)
{
    if (!buf || buflen < 12) {
        errno = ERANGE;
        return -1;
    }
    int id = 0;
    if (ioctl(fd, TIOCGPTN, &id) != 0)
        return -1;
    const int length = snprintf(buf, buflen, "/dev/pts/%d", id);
    if (length < 0 || (unsigned int)length >= buflen) {
        errno = ERANGE;
        return -1;
    }
    return 0;
}

char *ptsname(int fd)
{
    static char path[32];
    return ptsname_r(fd, path, sizeof(path)) == 0 ? path : NULL;
}

int openpty(int *amaster, int *aslave, char *name, const struct termios *termp, const struct winsize *winp)
{
    if (!amaster || !aslave) {
        errno = EINVAL;
        return -1;
    }
    const int master = posix_openpt(O_RDWR);
    if (master < 0)
        return -1;
    if (grantpt(master) != 0 || unlockpt(master) != 0) {
        close(master);
        return -1;
    }

    char path[32];
    if (ptsname_r(master, path, sizeof(path)) != 0) {
        close(master);
        return -1;
    }
    const int slave = open(path, O_RDWR);
    if (slave < 0) {
        close(master);
        return -1;
    }
    if ((termp && tcsetattr(slave, TCSANOW, termp) != 0) || (winp && ioctl(slave, TIOCSWINSZ, winp) != 0)) {
        close(slave);
        close(master);
        return -1;
    }

    *amaster = master;
    *aslave = slave;
    if (name)
        snprintf(name, 32, "%s", path);
    return 0;
}
