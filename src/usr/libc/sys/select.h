#pragma once

#include <sys/time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The native poll syscall accepts at most this many descriptors. */
#define FD_SETSIZE 1024
#define __UNIOS_FD_WORD_BITS (8 * sizeof(unsigned long))
#define __UNIOS_FD_WORDS (FD_SETSIZE / __UNIOS_FD_WORD_BITS)

typedef struct
{
    unsigned long fds_bits[__UNIOS_FD_WORDS];
} fd_set;

static inline void __unios_fd_zero(fd_set *set)
{
    for (unsigned int word = 0; word < __UNIOS_FD_WORDS; word++)
        set->fds_bits[word] = 0;
}

static inline void __unios_fd_set(int fd, fd_set *set)
{
    if (fd < 0 || fd >= FD_SETSIZE)
        return;
    set->fds_bits[(unsigned int)fd / __UNIOS_FD_WORD_BITS] |= 1UL << ((unsigned int)fd % __UNIOS_FD_WORD_BITS);
}

static inline void __unios_fd_clr(int fd, fd_set *set)
{
    if (fd < 0 || fd >= FD_SETSIZE)
        return;
    set->fds_bits[(unsigned int)fd / __UNIOS_FD_WORD_BITS] &= ~(1UL << ((unsigned int)fd % __UNIOS_FD_WORD_BITS));
}

static inline int __unios_fd_isset(int fd, const fd_set *set)
{
    if (fd < 0 || fd >= FD_SETSIZE)
        return 0;
    return (set->fds_bits[(unsigned int)fd / __UNIOS_FD_WORD_BITS] &
            (1UL << ((unsigned int)fd % __UNIOS_FD_WORD_BITS))) != 0;
}

/* Out-of-range descriptors are ignored by FD_SET/FD_CLR and clear for
 * FD_ISSET, so a bad descriptor cannot index outside fd_set. */
#define FD_ZERO(set) __unios_fd_zero((set))
#define FD_SET(fd, set) __unios_fd_set((fd), (set))
#define FD_CLR(fd, set) __unios_fd_clr((fd), (set))
#define FD_ISSET(fd, set) __unios_fd_isset((fd), (set))

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout);

#ifdef __cplusplus
}
#endif
