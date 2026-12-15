#pragma once

#include <sys/ioctl.h>
#include <termios.h>

#ifdef __cplusplus
extern "C" {
#endif

int posix_openpt(int flags);
int getpt(void);
int grantpt(int fd);
int unlockpt(int fd);
char *ptsname(int fd);
int ptsname_r(int fd, char *buf, unsigned int buflen);
int openpty(int *amaster, int *aslave, char *name, const struct termios *termp, const struct winsize *winp);

#ifdef __cplusplus
}
#endif
