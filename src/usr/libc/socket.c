#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <uapi/syscalls.h>

#include "err.h"
#include "stdio.h"
#include "syscall.h"
#include "unistd.h"

int socket(int domain, int type, int protocol)
{
    return ret_int((int64_t)syscall3(SYS_SOCKET, (uint64_t)domain, (uint64_t)type, (uint64_t)protocol));
}

int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen)
{
    return ret_int((int64_t)syscall3(SYS_BIND, (uint64_t)sockfd, (uint64_t)addr, (uint64_t)addrlen));
}

int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen)
{
    return ret_int((int64_t)syscall3(SYS_CONNECT, (uint64_t)sockfd, (uint64_t)addr, (uint64_t)addrlen));
}

int listen(int sockfd, int backlog)
{
    return ret_int((int64_t)syscall2(SYS_LISTEN, (uint64_t)sockfd, (uint64_t)backlog));
}

int accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen)
{
    return ret_int((int64_t)syscall3(SYS_ACCEPT, (uint64_t)sockfd, (uint64_t)addr, (uint64_t)addrlen));
}

int accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
    const int fd = accept(sockfd, addr, addrlen);
    if (fd < 0)
        return -1;
    if ((flags & SOCK_CLOEXEC) != 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        const int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    if ((flags & SOCK_NONBLOCK) != 0) {
        const int status = fcntl(fd, F_GETFL);
        if (status < 0 || fcntl(fd, F_SETFL, status | O_NONBLOCK) != 0) {
            const int err = errno;
            close(fd);
            errno = err;
            return -1;
        }
    }
    return fd;
}

ssize_t sendto(int sockfd, const void *buf, size_t len, int flags, const struct sockaddr *dest_addr, socklen_t addrlen)
{
    return ret_i64((int64_t)syscall6(SYS_SENDTO, (uint64_t)sockfd, (uint64_t)buf, (uint64_t)len, (uint64_t)flags,
                                     (uint64_t)dest_addr, (uint64_t)addrlen));
}

ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags, struct sockaddr *src_addr, socklen_t *addrlen)
{
    return ret_i64((int64_t)syscall6(SYS_RECVFROM, (uint64_t)sockfd, (uint64_t)buf, (uint64_t)len, (uint64_t)flags,
                                     (uint64_t)src_addr, (uint64_t)addrlen));
}

ssize_t sendmsg(int sockfd, const struct msghdr *msg, int flags)
{
    return ret_i64((int64_t)syscall3(SYS_SENDMSG, (uint64_t)sockfd, (uint64_t)msg, (uint64_t)flags));
}

ssize_t recvmsg(int sockfd, struct msghdr *msg, int flags)
{
    return ret_i64((int64_t)syscall3(SYS_RECVMSG, (uint64_t)sockfd, (uint64_t)msg, (uint64_t)flags));
}

ssize_t send(int sockfd, const void *buf, size_t len, int flags)
{
    return sendto(sockfd, buf, len, flags, NULL, 0);
}

ssize_t recv(int sockfd, void *buf, size_t len, int flags)
{
    return recvfrom(sockfd, buf, len, flags, NULL, NULL);
}

int shutdown(int sockfd, int how)
{
    return ret_int((int64_t)syscall2(SYS_SHUTDOWN, (uint64_t)sockfd, (uint64_t)how));
}

int getsockname(int sockfd, struct sockaddr *addr, socklen_t *addrlen)
{
    return ret_int((int64_t)syscall3(SYS_GETSOCKNAME, (uint64_t)sockfd, (uint64_t)addr, (uint64_t)addrlen));
}

int getpeername(int sockfd, struct sockaddr *addr, socklen_t *addrlen)
{
    return ret_int((int64_t)syscall3(SYS_GETPEERNAME, (uint64_t)sockfd, (uint64_t)addr, (uint64_t)addrlen));
}

int setsockopt(int sockfd, int level, int optname, const void *optval, socklen_t optlen)
{
    return ret_int((int64_t)syscall5(SYS_SETSOCKOPT, (uint64_t)sockfd, (uint64_t)level, (uint64_t)optname,
                                     (uint64_t)optval, (uint64_t)optlen));
}

int getsockopt(int sockfd, int level, int optname, void *optval, socklen_t *optlen)
{
    return ret_int((int64_t)syscall5(SYS_GETSOCKOPT, (uint64_t)sockfd, (uint64_t)level, (uint64_t)optname,
                                     (uint64_t)optval, (uint64_t)optlen));
}

// ---- uniOS extensions -----------------------------------------------------------

int resolve_host(const char *hostname, struct in_addr *out_addr)
{
    if (!hostname || !out_addr) {
        errno = EFAULT;
        return -1;
    }
    return ret_int((int64_t)syscall2(SYS_RESOLVE, (uint64_t)hostname, (uint64_t)out_addr));
}

int net_status(NetStatus *out)
{
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    return ret_int((int64_t)syscall1(SYS_NET_STATUS, (uint64_t)out));
}

int ping_host(uint32_t ip, uint32_t timeout_ms, uint32_t *rtt_ms)
{
    if (!rtt_ms) {
        errno = EFAULT;
        return -1;
    }
    return ret_int((int64_t)syscall3(SYS_PING, (uint64_t)ip, (uint64_t)timeout_ms, (uint64_t)rtt_ms));
}

int net_renew(void)
{
    return ret_int((int64_t)syscall0(SYS_NET_RENEW));
}

// ---- Byte order and text addresses ------------------------------------------------

uint16_t htons(uint16_t v)
{
    return (uint16_t)((v << 8) | (v >> 8));
}
uint16_t ntohs(uint16_t v)
{
    return htons(v);
}
uint32_t htonl(uint32_t v)
{
    return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF);
}
uint32_t ntohl(uint32_t v)
{
    return htonl(v);
}

int inet_pton(int af, const char *src, void *dst)
{
    if (af != AF_INET) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if (!src || !dst) {
        errno = EFAULT;
        return -1;
    }

    // Four decimal octets in memory order: the first one is the first byte.
    unsigned char *out = (unsigned char *)dst;
    for (int octet = 0; octet < 4; octet++) {
        int value = 0;
        int digits = 0;
        const char *first_digit = src;
        while (*src >= '0' && *src <= '9') {
            value = value * 10 + (*src++ - '0');
            if (++digits > 3 || value > 255)
                return 0;
        }
        if (digits == 0 || (digits > 1 && *first_digit == '0'))
            return 0;
        out[octet] = (unsigned char)value;
        if (octet < 3) {
            if (*src++ != '.')
                return 0;
        }
    }
    return *src == '\0' ? 1 : 0;
}

const char *inet_ntop(int af, const void *src, char *dst, socklen_t size)
{
    if (af != AF_INET) {
        errno = EAFNOSUPPORT;
        return NULL;
    }
    if (!src || !dst) {
        errno = EFAULT;
        return NULL;
    }
    if (size < INET_ADDRSTRLEN) {
        errno = ENOSPC;
        return NULL;
    }
    const unsigned char *in = (const unsigned char *)src;
    snprintf(dst, size, "%u.%u.%u.%u", in[0], in[1], in[2], in[3]);
    return dst;
}

in_addr_t inet_addr(const char *cp)
{
    struct in_addr addr;
    if (inet_pton(AF_INET, cp, &addr) != 1)
        return (in_addr_t)INADDR_BROADCAST; // INADDR_NONE
    return addr.s_addr;
}
