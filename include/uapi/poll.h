#pragma once
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* poll(2) event bits (poll's own values; epoll's differ for OUT, ERR and HUP). */
#define POLLIN 0x0001
#define POLLPRI 0x0002
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010
#define POLLNVAL 0x0020
#define POLLRDNORM 0x0040
#define POLLWRNORM 0x0080
#define POLLRDBAND 0x0100
#define POLLWRBAND 0x0200
#define POLLRDHUP 0x2000

struct pollfd
{
    int fd;
    short events;  // requested
    short revents; // returned
};

#ifdef __cplusplus
}
#endif
