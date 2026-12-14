#pragma once
#include <stdint.h>
#include <stddef.h>
#include <uapi/poll.h>
#include <uapi/syscalls_ext.h>

struct SyscallFrame;

int64_t sys_epoll_create(int size);
int64_t sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event);
int64_t sys_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout);

// poll(2). `sys_poll` takes the user's array; `poll_fds` works on kernel
// memory. Both fill revents and answer how many descriptors have any (0 on
// a timeout), or -errno.
int64_t sys_poll(struct pollfd *fds, nfds_t nfds, int timeout);
[[nodiscard]] int64_t poll_fds(struct pollfd *fds, nfds_t nfds, int timeout);
