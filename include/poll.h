#pragma once
#include <sys/types.h>
#include <uapi/poll.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Readiness of several descriptors at once, level-triggered. Fills revents
 * and answers how many descriptors have any (0 when `timeout` ms passed
 * first; a negative timeout waits forever), or -1 with errno set. */
int poll(struct pollfd *fds, nfds_t nfds, int timeout);

#ifdef __cplusplus
}
#endif
