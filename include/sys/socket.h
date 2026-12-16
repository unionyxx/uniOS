#pragma once
#include <stddef.h>
#include <sys/types.h>
#include <uapi/socket.h>
#include <uapi/syscalls_ext.h> // NetStatus
#include <uapi/time.h>         // struct timeval, for SO_RCVTIMEO

#ifdef __cplusplus
extern "C" {
#endif

/* Every socket call answers 0 (or a byte count) on success and -1 with
 * errno set on failure. A blocking call waits for the operation; on a
 * socket made non-blocking (O_NONBLOCK, or MSG_DONTWAIT for one call) it
 * answers EAGAIN instead. */

int socket(int domain, int type, int protocol);
int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen);
int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen);
int listen(int sockfd, int backlog);
int accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen);
int accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags);
ssize_t send(int sockfd, const void *buf, size_t len, int flags);
ssize_t recv(int sockfd, void *buf, size_t len, int flags);
ssize_t sendto(int sockfd, const void *buf, size_t len, int flags, const struct sockaddr *dest_addr, socklen_t addrlen);
ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags, struct sockaddr *src_addr, socklen_t *addrlen);
ssize_t sendmsg(int sockfd, const struct msghdr *msg, int flags);
ssize_t recvmsg(int sockfd, struct msghdr *msg, int flags);
int shutdown(int sockfd, int how);
int getsockname(int sockfd, struct sockaddr *addr, socklen_t *addrlen);
int getpeername(int sockfd, struct sockaddr *addr, socklen_t *addrlen);
int setsockopt(int sockfd, int level, int optname, const void *optval, socklen_t optlen);
int getsockopt(int sockfd, int level, int optname, void *optval, socklen_t *optlen);

/* Byte order of the on-wire fields. */
uint16_t htons(uint16_t hostshort);
uint16_t ntohs(uint16_t netshort);
uint32_t htonl(uint32_t hostlong);
uint32_t ntohl(uint32_t netlong);

/* Addresses in text form: inet_ntop writes at least INET_ADDRSTRLEN bytes
 * and returns `dst`, or NULL with errno set. */
#define INET_ADDRSTRLEN 16
int inet_pton(int af, const char *src, void *dst);
const char *inet_ntop(int af, const void *src, char *dst, socklen_t size);
in_addr_t inet_addr(const char *cp); // INADDR_NONE (the broadcast address) when malformed

/* uniOS extensions: the kernel's host name lookup and network status.
 * ping_host answers 0 and the round-trip time in ms, or -1 with errno. */
int resolve_host(const char *hostname, struct in_addr *out_addr);
int net_status(NetStatus *out);
int ping_host(uint32_t ip, uint32_t timeout_ms, uint32_t *rtt_ms);
int net_renew(void);

#ifdef __cplusplus
}
#endif
