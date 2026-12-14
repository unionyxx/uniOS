#include <errno.h>
#include <netdb.h>
#include <stdlib.h>
#include <string.h>

#include "stdio.h"

// The services programs name instead of giving their port.
static const struct
{
    const char *name;
    uint16_t port;
} k_services[] = {
    {"echo", 7},     {"discard", 9}, {"daytime", 13}, {"ftp-data", 20}, {"ftp", 21},     {"ssh", 22},
    {"telnet", 23},  {"smtp", 25},   {"time", 37},    {"domain", 53},   {"http", 80},    {"pop3", 110},
    {"sunrpc", 111}, {"nntp", 119},  {"ntp", 123},    {"imap2", 143},   {"snmp", 161},   {"ldap", 389},
    {"https", 443},  {"ldaps", 636}, {"imaps", 993},  {"pop3s", 995},   {"mysql", 3306},
};

static int service_port(const char *service, uint16_t *port)
{
    if (!service || !*service)
        return 0;
    char *end = NULL;
    unsigned long value = strtoul(service, &end, 10);
    if (end && *end == '\0' && end != service && value <= 65535) {
        *port = htons((uint16_t)value);
        return 0;
    }
    for (size_t i = 0; i < sizeof(k_services) / sizeof(k_services[0]); i++) {
        if (strcmp(service, k_services[i].name) == 0) {
            *port = htons(k_services[i].port);
            return 0;
        }
    }
    return EAI_SERVICE;
}

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
    if (!res) {
        errno = EINVAL;
        return EAI_FAIL;
    }
    *res = NULL;

    struct addrinfo defaults = {0};
    if (!hints)
        hints = &defaults;
    if (hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET)
        return EAI_FAMILY;

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    if (!node) {
        if ((hints->ai_flags & AI_PASSIVE) == 0)
            return EAI_NONAME;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, node, &addr.sin_addr) != 1) {
        if ((hints->ai_flags & AI_NUMERICHOST) != 0)
            return EAI_NONAME;
        if (resolve_host(node, &addr.sin_addr) != 0)
            return EAI_NONAME;
    }

    int err = service_port(service, &addr.sin_port);
    if (err != 0)
        return err;

    // One entry per socket type unless the caller named one.
    const int types[] = {SOCK_DGRAM, SOCK_STREAM};
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (hints->ai_socktype != 0 && hints->ai_socktype != types[i])
            continue;
        struct addrinfo *entry = calloc(1, sizeof(*entry));
        struct sockaddr_in *copy = malloc(sizeof(*copy));
        if (!entry || !copy) {
            free(entry);
            free(copy);
            freeaddrinfo(*res);
            *res = NULL;
            return EAI_MEMORY;
        }
        *copy = addr;
        entry->ai_flags = hints->ai_flags;
        entry->ai_family = AF_INET;
        entry->ai_socktype = types[i];
        entry->ai_protocol = types[i] == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
        entry->ai_addrlen = sizeof(*copy);
        entry->ai_addr = (struct sockaddr *)copy;
        entry->ai_next = *res;
        *res = entry;
    }
    return *res ? 0 : EAI_SERVICE;
}

void freeaddrinfo(struct addrinfo *res)
{
    while (res) {
        struct addrinfo *next = res->ai_next;
        free(res->ai_addr);
        free(res->ai_canonname);
        free(res);
        res = next;
    }
}

const char *gai_strerror(int errcode)
{
    switch (errcode) {
        case 0:
            return "Success";
        case EAI_NONAME:
            return "Name or service not known";
        case EAI_SERVICE:
            return "Service not known";
        case EAI_MEMORY:
            return "Out of memory";
        case EAI_FAMILY:
            return "Address family not supported";
        default:
            return "Name resolution failed";
    }
}
