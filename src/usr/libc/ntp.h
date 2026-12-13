#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NTP_DEFAULT_SERVER "pool.ntp.org"

// SNTP client over the kernel UDP sockets: resolve the server, send a mode-3
// request to UDP/123, validate the reply (server mode, sane stratum, originate
// timestamp echoes our nonce) and return UTC epoch seconds corrected by half
// the measured round-trip time. Three attempts, two seconds each. Returns 0
// on success, -1 on any failure (no network, no reply, invalid reply).
int ntp_query(const char *server, uint64_t *utc_epoch);

// ntp_query + SYS_SET_TIME: discipline the kernel wall clock to the server's
// UTC. out_epoch is optional and receives the synced epoch on success.
int ntp_sync(const char *server, uint64_t *out_epoch);

#ifdef __cplusplus
}
#endif
