#pragma once
#include <stddef.h>
#include <sys/types.h>
#include <uapi/socket.h>

struct sockaddr;

// Sockets as file descriptors. A socket is a vnode whose read, write, poll
// and close operations drive the UDP or TCP slot it was created over, so
// dup, fork, close, fcntl (O_NONBLOCK) and poll work on it like on any
// other descriptor. These functions take kernel pointers: the syscall
// layer copies addresses and data through bounce buffers. They answer 0
// (or a byte count, or a descriptor) and -errno.
[[nodiscard]] int64_t sockfd_create(int domain, int type, int protocol);
[[nodiscard]] int64_t sockfd_bind(int fd, const struct sockaddr *addr, socklen_t len);
[[nodiscard]] int64_t sockfd_connect(int fd, const struct sockaddr *addr, socklen_t len);
[[nodiscard]] int64_t sockfd_listen(int fd, int backlog);
// `flags` are SOCK_NONBLOCK / SOCK_CLOEXEC for the accepted descriptor;
// addr and len (either may be null) receive the peer.
[[nodiscard]] int64_t sockfd_accept(int fd, struct sockaddr *addr, socklen_t *len, int flags);
[[nodiscard]] int64_t sockfd_sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *dest,
                                    socklen_t dest_len);
[[nodiscard]] int64_t sockfd_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *source,
                                      socklen_t *source_len);
[[nodiscard]] int64_t sockfd_sendmsg(int fd, const void *buf, size_t len, int flags, const struct sockaddr *dest,
                                     socklen_t dest_len, const void *control, size_t control_len);
[[nodiscard]] int64_t sockfd_recvmsg(int fd, void *buf, size_t len, int flags, struct sockaddr *source,
                                     socklen_t *source_len, void *control, size_t *control_len, int *message_flags);
[[nodiscard]] int64_t sockfd_shutdown(int fd, int how);
[[nodiscard]] int64_t sockfd_getsockname(int fd, struct sockaddr *addr, socklen_t *len);
[[nodiscard]] int64_t sockfd_getpeername(int fd, struct sockaddr *addr, socklen_t *len);
[[nodiscard]] int64_t sockfd_setsockopt(int fd, int level, int optname, const void *value, socklen_t len);
[[nodiscard]] int64_t sockfd_getsockopt(int fd, int level, int optname, void *value, socklen_t *len);
