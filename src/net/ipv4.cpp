#include <kernel/debug.h>
#include <kernel/mm/heap.h>
#include <kernel/net/arp.h>
#include <kernel/net/ethernet.h>
#include <kernel/net/icmp.h>
#include <kernel/net/ipv4.h>
#include <kernel/net/net.h>
#include <kernel/net/tcp.h>
#include <kernel/net/udp.h>
#include <kernel/sync/spinlock.h>

static uint16_t ip_id_counter = 0;

void ipv4_init()
{
    ip_id_counter = 0;
    KLOG(LogModule::Net, LogLevel::Info, "ipv4: layer initialized");
}

uint16_t ipv4_checksum(const void *data, uint16_t length)
{
    const uint16_t *ptr = (const uint16_t *)data;
    uint32_t sum = 0;

    while (length > 1) {
        sum += *ptr++;
        length -= 2;
    }

    // Handle odd byte
    if (length > 0) {
        sum += *(const uint8_t *)ptr;
    }

    // Fold 32-bit sum to 16 bits
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }

    return (uint16_t)~sum;
}

uint32_t ip_make(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    return (uint32_t)a | ((uint32_t)b << 8) | ((uint32_t)c << 16) | ((uint32_t)d << 24);
}

void ip_format(uint32_t ip, char *buf)
{
    if (!buf)
        return;
    int i = 0;

    auto append_num = [&](uint8_t n) {
        if (n >= 100)
            buf[i++] = '0' + (n / 100);
        if (n >= 10)
            buf[i++] = '0' + ((n / 10) % 10);
        buf[i++] = '0' + (n % 10);
    };

    append_num(ip & 0xFF);
    buf[i++] = '.';
    append_num((ip >> 8) & 0xFF);
    buf[i++] = '.';
    append_num((ip >> 16) & 0xFF);
    buf[i++] = '.';
    append_num((ip >> 24) & 0xFF);
    buf[i] = '\0';
}

void ipv4_receive(const void *data, uint16_t length)
{
    if (!data || length < IPV4_HEADER_SIZE) {
        return;
    }

    const IPv4Header *hdr = reinterpret_cast<const IPv4Header *>(data);

    uint8_t version = (hdr->ihl_version >> 4) & 0x0F;
    if (version != 4) {
        return;
    }

    uint8_t ihl = (hdr->ihl_version & 0x0F) * 4;
    if (ihl < 20 || ihl > length) {
        return;
    }

    // The IPv4 header checksum is mandatory; a zero value is invalid, so
    // validate unconditionally instead of trusting segments that skip it.
    {
        uint16_t orig_checksum = hdr->checksum;
        uint8_t header_copy[60];
        for (int i = 0; i < ihl; i++) {
            header_copy[i] = ((const uint8_t *)data)[i];
        }
        reinterpret_cast<IPv4Header *>(header_copy)->checksum = 0;

        if (ipv4_checksum(header_copy, ihl) != orig_checksum) {
            KLOG(LogModule::Net, LogLevel::Warn, "ipv4: bad checksum");
            return;
        }
    }

    uint32_t our_ip = net_get_ip();
    // Accept only frames addressed to us or to the limited broadcast address.
    // The old class-E test was inverted, accepting all of 224.0.0.0/4 and
    // 240.0.0.0/4 (multicast + reserved) as "ours".
    if (hdr->dst_ip != our_ip && hdr->dst_ip != 0xFFFFFFFF)
        return;

    uint16_t total_length = ntohs(hdr->total_length);
    if (total_length < ihl || total_length > length)
        return;

    const uint8_t *payload = (const uint8_t *)data + ihl;
    uint16_t payload_len = total_length - ihl;

    switch (hdr->protocol) {
        case IP_PROTO_ICMP:
            icmp_receive(payload, payload_len, hdr->src_ip);
            break;
        case IP_PROTO_UDP:
            udp_receive(payload, payload_len, hdr->src_ip, hdr->dst_ip);
            break;
        case IP_PROTO_TCP:
            tcp_receive(payload, payload_len, hdr->src_ip, hdr->dst_ip);
            break;
        default:
            // Unknown protocol
            break;
    }
}

static Spinlock tx_lock = SPINLOCK_INIT;
static uint8_t tx_buffer[1600];

// The IP that actually needs a link-layer address for delivering to dst_ip:
// the destination itself when on-link, the default gateway otherwise.
uint32_t ipv4_route_resolve_ip(uint32_t dst_ip)
{
    if (dst_ip == 0xFFFFFFFF)
        return dst_ip;
    const uint32_t our_ip = net_get_ip();
    const uint32_t netmask = net_get_netmask();
    const uint32_t gateway = net_get_gateway();
    if ((dst_ip & netmask) == (our_ip & netmask))
        return dst_ip;
    if (gateway != 0)
        return gateway;
    return dst_ip;
}

bool ipv4_send(uint32_t dst_ip, uint8_t protocol, const void *data, uint16_t length)
{
    if ((!data && length > 0) || dst_ip == 0)
        return false;
    if (length > 1480) { // MTU - IP header
        KLOG(LogModule::Net, LogLevel::Warn, "ipv4: payload too large");
        return false;
    }

    // Resolve MAC before taking the IPv4 TX lock. arp_resolve() is
    // non-blocking (it may emit a request but never polls), so this stays
    // safe under any caller-held lock; a cache miss simply fails the send
    // and the caller retries after the poll loop has learned the reply.
    uint8_t dst_mac[6];
    uint32_t resolve_ip = ipv4_route_resolve_ip(dst_ip);

    if (!arp_resolve(resolve_ip, dst_mac)) {
        return false;
    }

    // Static TX buffer avoids large stack frames in deep network call chains.
    uint64_t flags = spinlock_acquire_irqsave(&tx_lock);
    uint8_t *packet = tx_buffer;

    IPv4Header *hdr = reinterpret_cast<IPv4Header *>(packet);

    hdr->ihl_version = 0x45; // Version 4, IHL 5 (20 bytes)
    hdr->tos = 0;
    hdr->total_length = htons(IPV4_HEADER_SIZE + length);
    hdr->identification = htons(ip_id_counter++);
    hdr->flags_fragment = 0; // No fragmentation
    hdr->ttl = IPV4_DEFAULT_TTL;
    hdr->protocol = protocol;
    hdr->checksum = 0;
    hdr->src_ip = net_get_ip();
    hdr->dst_ip = dst_ip;

    hdr->checksum = ipv4_checksum(hdr, IPV4_HEADER_SIZE);

    uint8_t *payload = packet + IPV4_HEADER_SIZE;
    const uint8_t *src = (const uint8_t *)data;
    for (uint16_t i = 0; i < length; i++) {
        payload[i] = src[i];
    }

    bool result = ethernet_send(dst_mac, ETH_TYPE_IPV4, packet, IPV4_HEADER_SIZE + length);
    spinlock_release_irqrestore(&tx_lock, flags);
    return result;
}
