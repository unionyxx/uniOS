#pragma once
#include <sys/types.h>
#include <uapi/uio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Address and protocol families. */
#define AF_UNSPEC 0
#define AF_UNIX 1
#define AF_INET 2
#define AF_INET6 10
#define PF_UNSPEC AF_UNSPEC
#define PF_UNIX AF_UNIX
#define PF_INET AF_INET
#define PF_INET6 AF_INET6

/* Socket types (the low bits of the `type` argument of socket()). */
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_RAW 3
#define SOCK_NONBLOCK 0x800
#define SOCK_CLOEXEC 0x80000

/* Protocol numbers. */
#define IPPROTO_IP 0
#define IPPROTO_ICMP 1
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17

/* Shutdown directions. */
#define SHUT_RD 0
#define SHUT_WR 1
#define SHUT_RDWR 2

/* send()/recv() flags. */
#define MSG_OOB 0x1
#define MSG_PEEK 0x2
#define MSG_DONTROUTE 0x4
#define MSG_CTRUNC 0x8
#define MSG_TRUNC 0x20
#define MSG_DONTWAIT 0x40
#define MSG_NOSIGNAL 0x2000
#define MSG_CMSG_CLOEXEC 0x40000000

/* setsockopt()/getsockopt() levels and option names. */
#define SOL_SOCKET 1
#define SOL_IP 0
#define SOL_TCP 6

#define SCM_RIGHTS 1

#define SO_DEBUG 1
#define SO_REUSEADDR 2
#define SO_TYPE 3
#define SO_ERROR 4
#define SO_DONTROUTE 5
#define SO_BROADCAST 6
#define SO_SNDBUF 7
#define SO_RCVBUF 8
#define SO_KEEPALIVE 9
#define SO_OOBINLINE 10
#define SO_LINGER 13
#define SO_RCVTIMEO 20
#define SO_SNDTIMEO 21
#define SO_ACCEPTCONN 30
#define SO_DOMAIN 39
#define SO_PROTOCOL 38

typedef uint16_t sa_family_t;
typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;

struct sockaddr
{
    sa_family_t sa_family;
    char sa_data[14];
};

/* Scatter/gather messages and ancillary data use the Linux/x86-64 LP64 ABI. */
struct msghdr
{
    void *msg_name;
    socklen_t msg_namelen;
    struct iovec *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    unsigned int msg_flags;
};

struct cmsghdr
{
    size_t cmsg_len;
    int cmsg_level;
    int cmsg_type;
};

#define CMSG_ALIGN(len) (((len) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#define CMSG_LEN(len) (CMSG_ALIGN(sizeof(struct cmsghdr)) + (len))
#define CMSG_SPACE(len) (CMSG_ALIGN(len) + CMSG_ALIGN(sizeof(struct cmsghdr)))
#define CMSG_DATA(cmsg) ((unsigned char *)(cmsg) + CMSG_ALIGN(sizeof(struct cmsghdr)))
#define CMSG_FIRSTHDR(mhdr)                                                                                            \
    ((mhdr)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr *)(mhdr)->msg_control : (struct cmsghdr *)0)

static inline struct cmsghdr *__unios_cmsg_nxthdr(struct msghdr *mhdr, struct cmsghdr *cmsg)
{
    unsigned char *control = (unsigned char *)mhdr->msg_control;
    unsigned char *current = (unsigned char *)cmsg;
    size_t offset;
    size_t padding;
    size_t remaining;

    if (cmsg->cmsg_len < sizeof(struct cmsghdr))
        return (struct cmsghdr *)0;

    offset = (size_t)(current - control);
    if (offset > mhdr->msg_controllen)
        return (struct cmsghdr *)0;
    remaining = mhdr->msg_controllen - offset;

    /* Check the current and next headers without rounding a malicious
     * cmsg_len past SIZE_MAX. */
    padding = (sizeof(size_t) - (cmsg->cmsg_len & (sizeof(size_t) - 1))) & (sizeof(size_t) - 1);
    if (remaining < sizeof(struct cmsghdr) + padding || remaining - sizeof(struct cmsghdr) - padding < cmsg->cmsg_len)
        return (struct cmsghdr *)0;

    return (struct cmsghdr *)(current + cmsg->cmsg_len + padding);
}

#define CMSG_NXTHDR(mhdr, cmsg) __unios_cmsg_nxthdr((mhdr), (cmsg))

/* IPv4 addresses travel in network byte order (the first octet is the
 * first byte in memory). */
struct in_addr
{
    uint32_t s_addr;
};

struct sockaddr_in
{
    sa_family_t sin_family;
    in_port_t sin_port;
    struct in_addr sin_addr;
    unsigned char sin_zero[8];
};

#define INADDR_ANY 0u
#define INADDR_LOOPBACK 0x7f000001u
#define INADDR_BROADCAST 0xffffffffu
#define INADDR_NONE 0xffffffffu

#ifdef __cplusplus
}
#endif
