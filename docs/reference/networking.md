# Networking

The network stack (`src/net/`) is a freestanding, fully polled IPv4 stack in the kernel. Userspace reaches it through descriptor-based socket syscalls and consumes it through the shell (`resolve`, `ifconfig`, `ping`, `fetch`, and `dhcp`) and native socket APIs. Local AF_UNIX sockets live in the same descriptor backend but need no NIC.

## NIC Selection and Polling

`net_init()` (deferred boot task) tries e1000 first, then RTL8139; the first success wins and exactly one NIC is active. Both drivers are interrupt-free: masks are cleared and `net_poll()` drains receive state. `net_poll()` polls the driver, feeds up to 32 packets into the ethernet layer, then runs TCP timers and DHCP lease maintenance. It is called from the kernel idle loop every 10th iteration and from blocking network waits (DHCP, DNS, `arp_resolve_blocking`). A spinlock serializes concurrent `net_poll()` callers (idle-loop pump vs. a syscall blocked in a network wait); re-entrancy is impossible because ARP resolution no longer polls.

There is no mbuf abstraction: each layer owns static 1600-byte staging buffers under spinlocks. TCP transmit segments are malloc'd per packet.

| Layer | Files |
| --- | --- |
| NIC dispatch/config | `net.cpp` |
| Ethernet, ARP | `ethernet.cpp`, `arp.cpp` |
| IPv4, ICMP | `ipv4.cpp`, `icmp.cpp` |
| UDP, TCP | `udp.cpp`, `tcp.cpp` (+ `tcp_congestion.h`) |
| DHCP, DNS | `dhcp.cpp`, `dns.cpp` |

## Ethernet and ARP

- Ethernet accepts unicast-to-us and broadcast only; payloads below 46 bytes are padded; sending rejects zero destinations and payloads over 1500.
- ARP table: 32 entries, no aging (entries never expire); a full table evicts round-robin (never a fixed slot, so the default gateway cannot be dropped by table churn).
- `arp_resolve()` is non-blocking: cache hits return the MAC; a miss emits one request (rate-limited to one per target per second) and returns false. It is safe under any lock - it never polls, sleeps, or re-enters the stack. TX paths treat false as "send failed, retry later".
- `arp_resolve_blocking(ip, mac, timeout_ms)` is for syscall-level callers that hold no network locks (`tcp_connect`, `dns_attempt`): it polls and yields until the table entry appears.
- Incoming ARP teaches the table on every packet (gratuitous learning) and replies to requests targeting our IP.
- A debug-only net self-test task runs after DHCP: it blocking-resolves the gateway and resolves a name through the emulated DNS, logging PASS/FAIL on the serial console.

## IPv4 and ICMP

- One global configuration (IP, netmask, gateway, DNS). No routing table: the next hop is the destination when on-link, else the gateway.
- No fragmentation and no reassembly. Payloads are capped at 1480 bytes (MTU 1500 minus the fixed 20-byte header). TTL 64, incrementing ID.
- Receive validates version/IHL/checksum/destination before dispatching to ICMP, UDP, or TCP.
- ICMP implements echo request/reply. No ICMP errors are generated or consumed. Echo is exposed to userland through `SYS_PING`: a ring of 8 outstanding probes matched by (identifier, sequence) — the reply path records RTT under the ring lock, the syscall claim/send/wait flow never holds the lock across polls. The shell `ping` resolves the host and sends up to 16 probes with RTT statistics.

## UDP

16 sockets, each with a single 1500-byte receive slot (overwrite semantics, no queue). Duplicate binds are rejected; an unbound `sendto` auto-binds a free ephemeral port (so replies are deliverable). Checksums use a pseudo-header; computed zero transmits as `0xFFFF`. Datagrams addressed to port 68 with no bound socket feed DHCP. A spinlock guards the socket table (alloc/bind/close and the receive handoff) against syscall-context cores; receive itself runs serialized inside `net_poll()`.

## DHCP

`dhcp_request()` runs at boot when the link is up: DISCOVER, wait for OFFER, REQUEST (option 50 + server id), wait for ACK, then configure IP/netmask/gateway/DNS. DISCOVER and REQUEST are each retried so a single lost frame does not leave the host unconfigured.

- Parsed options: subnet mask (1), router (3), DNS (6), server identifier (54), lease time (51; 86400 s default).
- Lease management: `dhcp_tick()` (called from `net_poll()`) arms T1 at half the lease, unicasts a renewal REQUEST with 5-second retries, and drops the address when the lease expires. No RELEASE/DECLINE is sent on shutdown.
- `SYS_NET_RENEW` (extended, 296) forces a full `dhcp_request()` exchange on demand — the shell `dhcp` command and the Settings Network "Renew DHCP Lease" button call it. Renewals are gated on `net_init()` completion and serialize through an in-flight guard (`-11` EAGAIN, `-19` ENODEV, `-16` EBUSY, `-100` ENETDOWN).
- Packets are hand-built Ethernet broadcasts (source 0.0.0.0) since no address exists yet.

## DNS

`dns_resolve(hostname)` returns the first A record:

- Literal dotted quads are parsed directly.
- Server: DHCP-provided DNS, falling back to `8.8.8.8`.
- Single question, RD flag only — the resolver relies entirely on a recursive server. No iteration, no referrals.
- Transport: one UDP socket on an ephemeral port, three attempts with fresh transaction IDs, no caching.
- Parsing validates ID/QR/RCODE, skips questions and answers with bounds checks, handles compression pointers, and returns the first A record with rdlength 4. The parser is pure and ktest-covered against hostile inputs.

## Socket API

Linux-numbered socket syscalls 41-55 (see [System calls](syscalls.md)) operate on real file descriptors. `read`, `write`, `close`, `dup`, fork inheritance, `fcntl(O_NONBLOCK)`, `poll`, and epoll therefore share the normal VFS lifetime rules. libc provides `sockaddr_in`, `sockaddr_un`, `sendmsg`, and `recvmsg`.

AF_INET supports TCP and UDP, including bind, connect, listen/accept for TCP, shutdown, names, socket options, and `SO_RCVTIMEO`. TCP connect blocks up to 5 seconds; send blocks while the send ring is full, and receive distinguishes EOF from a temporarily empty nonblocking socket.

AF_UNIX supports abstract and pathname stream/datagram sockets. Abstract names compare their exact length and bytes, including embedded NULs. Pathnames resolve against the caller's cwd and create real socket vnodes in the ephemeral unixfs mounted at `/tmp`; other filesystems return `EOPNOTSUPP`. Named entries have `S_IFSOCK`/`DT_SOCK` metadata and write-permission checks, cannot be opened as regular files, become stale on listener close, and can be unlinked while connections remain alive. Stream connections have bounded directional queues, backlog-limited pending accepts, send-before-accept, EOF after drain, `EPIPE`/`SIGPIPE`, and shutdown. Datagrams preserve record and source-address boundaries, auto-bind unbound senders, and support connected default destinations, zero-length records, `MSG_PEEK`, and `MSG_TRUNC`.

`sendmsg`/`recvmsg` deep-copy iovecs and control buffers. `SCM_RIGHTS` passes up to 16 references to the same open file descriptions, with atomic receiver installation, `MSG_CMSG_CLOEXEC`, `MSG_CTRUNC`, and `EMFILE` leaving the message queued. AF_UNIX socket descriptors themselves are rejected with `EOPNOTSUPP` until in-flight-reference garbage collection exists; memfds, regular files, pipes, devices, and INET sockets do not form Unix-queue cycles.

## NTP

Wall-clock sync is a userspace SNTP client in libc (`src/usr/libc/ntp.c`) over the UDP socket API: a 48-byte mode-3 request to port 123, reply validated by server mode, stratum and an originate-timestamp nonce, UTC taken from the server's transmit timestamp plus half the measured RTT. The timesync daemon (spawned by init) syncs at boot and hourly when `ntp_enabled` is set; Settings and the shell `ntp` command use the same client. The result feeds `SYS_SET_TIME`, which disciplines the kernel wall clock without writing the RTC. See [Time](time.md).

## Configuration

DHCP is the only configuration source; there is no static IP path. `SYS_NET_STATUS` (extended, `uapi/syscalls_ext.h`) snapshots the live state — ip/netmask/gateway/dns in host order, link state, DHCP-configured flag, and the active NIC kind — for `ifconfig` and the Settings Network tab. `ethernet_enabled` / `ethernet_use_dhcp` in `SYSTEM.CFG` are control-center toggles only — nothing in the kernel or stack reads them, and `net_init()` always runs and always attempts DHCP.

QEMU networking: the default interactive targets `run` and `run-serial` attach `-netdev user` with an e1000 device (slirp: DHCP server, DNS at 10.0.2.3, gateway 10.0.2.2 which also maps to the host's loopback); `run-headless` — the smoke suite's target — and `run-qemu` stay NIC-free. The `smoke-net` suite exercises DHCP, ARP, ICMP echo and a TCP HTTP download end-to-end (see [Testing](testing.md)).
