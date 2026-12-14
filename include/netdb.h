#pragma once
#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Address and service lookup. One result per request: IPv4, through the
 * kernel's resolver for a host name and a small table for a service name. */

#define AI_PASSIVE 1
#define AI_CANONNAME 2
#define AI_NUMERICHOST 4
#define AI_NUMERICSERV 8

#define NI_MAXHOST 1025
#define NI_MAXSERV 32

struct addrinfo
{
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    struct sockaddr *ai_addr;
    char *ai_canonname; // null
    struct addrinfo *ai_next;
};

/* Resolves `node` (a host name or a numeric address; null with AI_PASSIVE
 * is any address) and `service` (a port number or a service name). Returns
 * 0 with *res holding one entry to free with freeaddrinfo, or an EAI_*
 * code. */
#define EAI_NONAME -2
#define EAI_SERVICE -3
#define EAI_MEMORY -4
#define EAI_FAMILY -5
#define EAI_FAIL -6
int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res);
void freeaddrinfo(struct addrinfo *res);

const char *gai_strerror(int errcode);

#ifdef __cplusplus
}
#endif
