#include "ntp.h"

#include <string.h>
#include <sys/socket.h>
#include <uapi/syscalls.h>
#include <unistd.h>

#define NTP_PACKET_SIZE 48
#define NTP_UNIX_OFFSET 2208988800ULL // seconds between 1900 and 1970 epochs
#define NTP_TIMEOUT_MS 2000
#define NTP_ATTEMPTS 3

static uint32_t ntp_read32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void ntp_write32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

int ntp_query(const char *server, uint64_t *utc_epoch)
{
    if (!utc_epoch)
        return -1;
    if (!server || !*server)
        server = NTP_DEFAULT_SERVER;

    struct in_addr addr;
    if (resolve_host(server, &addr) != 0 || addr.s_addr == 0)
        return -1;

    const int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
        return -1;

    // One receive per attempt: it gives up on its own after the timeout.
    struct timeval timeout;
    timeout.tv_sec = NTP_TIMEOUT_MS / 1000;
    timeout.tv_usec = (NTP_TIMEOUT_MS % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    struct sockaddr_in dest;
    memset(&dest, 0, sizeof(dest));
    dest.sin_family = AF_INET;
    dest.sin_port = htons(123);
    dest.sin_addr = addr;

    // Nonce transmit timestamp: the server echoes it in originate, so stale
    // replies left in the single-slot UDP receive buffer cannot be accepted.
    const uint32_t nonce_sec = 0x4E545000u | ((uint32_t)get_ticks() & 0xFFFFu);
    uint8_t pkt[NTP_PACKET_SIZE];
    uint8_t reply[1500];

    for (int attempt = 0; attempt < NTP_ATTEMPTS; attempt++) {
        memset(pkt, 0, sizeof(pkt));
        pkt[0] = 0x23; // LI=0, VN=4, Mode=3 (client)
        const uint32_t nonce_frac = 0x80000000u | (uint32_t)attempt;
        ntp_write32(pkt + 40, nonce_sec);
        ntp_write32(pkt + 44, nonce_frac);
        if (sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dest, sizeof(dest)) < 0)
            break; // send failure means no usable network; retrying cannot help

        const uint64_t sent_tick = get_ticks();
        for (;;) {
            const uint64_t elapsed = get_ticks() - sent_tick;
            if (elapsed >= NTP_TIMEOUT_MS)
                break;
            const uint64_t remaining_ms = NTP_TIMEOUT_MS - elapsed;
            struct timeval remaining;
            remaining.tv_sec = (time_t)(remaining_ms / 1000);
            remaining.tv_usec = (suseconds_t)((remaining_ms % 1000) * 1000);
            if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &remaining, sizeof(remaining)) != 0)
                break;

            struct sockaddr_in src = {0};
            socklen_t src_len = sizeof(src);
            const int n = recvfrom(sock, reply, sizeof(reply), 0, (struct sockaddr *)&src, &src_len);
            if (n < 0)
                break; // timed out or interrupted
            if (n < NTP_PACKET_SIZE || src.sin_family != AF_INET || src.sin_addr.s_addr != dest.sin_addr.s_addr ||
                src.sin_port != dest.sin_port)
                continue;

            // The nonce came back as the originate timestamp: this answers
            // this request, not an earlier one. Anything else is drained only
            // until this attempt's deadline.
            if ((reply[0] & 7u) != 4 || reply[1] < 1 || reply[1] > 15 || ntp_read32(reply + 24) != nonce_sec ||
                ntp_read32(reply + 28) != nonce_frac)
                continue;

            const uint32_t sec = ntp_read32(reply + 40);
            const uint32_t frac = ntp_read32(reply + 44);
            // sec 0 is a kiss-o'-death / unsynchronized server: reject.
            if (sec > NTP_UNIX_OFFSET) {
                uint64_t epoch = (uint64_t)sec - NTP_UNIX_OFFSET + (frac >= 0x80000000u ? 1u : 0u);
                epoch += (get_ticks() - sent_tick) / 2000u; // half the RTT in ms
                if (epoch >= 946684800ULL && epoch < 4102444800ULL) {
                    close(sock);
                    *utc_epoch = epoch;
                    return 0;
                }
            }
            break;
        }
    }

    close(sock);
    return -1;
}

int ntp_sync(const char *server, uint64_t *out_epoch)
{
    uint64_t epoch = 0;
    if (ntp_query(server, &epoch) != 0)
        return -1;
    if (set_time(epoch) != 0)
        return -1;
    if (out_epoch)
        *out_epoch = epoch;
    return 0;
}
