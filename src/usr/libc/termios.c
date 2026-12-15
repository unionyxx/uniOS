#include "termios.h"

#include <errno.h>
#include <sys/ioctl.h>

int tcgetattr(int fd, struct termios *termios_p)
{
    return ioctl(fd, TCGETS, termios_p);
}

int tcsetattr(int fd, int optional_actions, const struct termios *termios_p)
{
    unsigned long request;
    switch (optional_actions) {
        case TCSANOW:
            request = TCSETS;
            break;
        case TCSADRAIN:
            request = TCSETSW;
            break;
        case TCSAFLUSH:
            request = TCSETSF;
            break;
        default:
            errno = EINVAL;
            return -1;
    }
    return ioctl(fd, request, termios_p);
}

speed_t cfgetispeed(const struct termios *termios_p)
{
    return termios_p->c_ispeed;
}

speed_t cfgetospeed(const struct termios *termios_p)
{
    return termios_p->c_ospeed;
}

int cfsetispeed(struct termios *termios_p, speed_t speed)
{
    termios_p->c_ispeed = speed;
    return 0;
}

int cfsetospeed(struct termios *termios_p, speed_t speed)
{
    termios_p->c_ospeed = speed;
    return 0;
}
