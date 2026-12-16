// Sockets as file descriptors (see net/sockfd.h). Everything here works on
// kernel buffers: the syscall layer copies user addresses and data in and
// out, so no socket call touches user memory.
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/net/net.h>
#include <kernel/net/sockfd.h>
#include <kernel/net/tcp.h>
#include <kernel/net/udp.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/syscall.h>
#include <kernel/time/timer.h>
#include <libk/kstring.h>
#include <uapi/errno.h>
#include <uapi/fcntl.h>
#include <uapi/signal.h>
#include <uapi/stat.h>
#include <uapi/syscalls.h>

#include "socket_internal.h"

namespace {

// The stacks take a 16-bit length per call.
constexpr size_t k_max_chunk = 65535;

// SO_RCVTIMEO / SO_SNDTIMEO travel as a struct timeval.
struct Timeval
{
    int64_t tv_sec;
    int64_t tv_usec;
};

using ReadyFn = bool (*)(SocketState *);

int64_t socket_read(VNode *node, void *buf, uint64_t size, uint64_t offset, File *file);
int64_t socket_write(VNode *node, const void *buf, uint64_t size, uint64_t offset, File *file);
int socket_poll(VNode *node, File *file, uint32_t events, uint32_t *revents);
void socket_close(VNode *node);

VNodeOps socket_ops = {.read = socket_read,
                       .write = socket_write,
                       .getdent = nullptr,
                       .poll = socket_poll,
                       .ioctl = nullptr,
                       .lookup = nullptr,
                       .create = nullptr,
                       .mkdir = nullptr,
                       .unlink = nullptr,
                       .rename = nullptr,
                       .truncate = nullptr,
                       .sync = nullptr,
                       .close = socket_close};

[[nodiscard]] SocketState *state_of(VNode *node)
{
    return static_cast<SocketState *>(node->fs_data);
}

[[nodiscard]] uint16_t swap_bytes(uint16_t value)
{
    return static_cast<uint16_t>((value >> 8) | (value << 8)); // the port's network byte order
}

// Decodes an IPv4 socket address: the port in host order and the address as
// the uint32_t the stack stores.
[[nodiscard]] static int64_t parse_inet(const struct sockaddr *addr, socklen_t len, uint32_t *ip, uint16_t *port)
{
    if (!addr || len < static_cast<socklen_t>(sizeof(struct sockaddr_in)))
        return -EINVAL;
    if (addr->sa_family != AF_INET)
        return -EAFNOSUPPORT;
    const auto *in = reinterpret_cast<const struct sockaddr_in *>(addr);
    *ip = in->sin_addr.s_addr;
    *port = swap_bytes(in->sin_port);
    return 0;
}

static void fill_inet(struct sockaddr *addr, socklen_t *len, uint32_t ip, uint16_t port)
{
    if (!addr || !len || *len == 0)
        return;
    struct sockaddr_in in = {};
    in.sin_family = AF_INET;
    in.sin_port = swap_bytes(port);
    in.sin_addr.s_addr = ip;
    const size_t room = *len;
    kstring::memcpy(addr, &in, room < sizeof(in) ? room : sizeof(in));
    *len = sizeof(in);
}

// The socket behind a descriptor of a socket call. Returns null with *err
// set to -EBADF (not an open descriptor) or -ENOTSOCK. The file reference
// belongs to the caller and is released with file_release().
[[nodiscard]] static SocketState *lookup_inet(int fd, File **file_out, int *err)
{
    *err = -EBADF;
    File *file = fd_get(fd);
    if (!file)
        return nullptr;
    if (!file->vnode || file->vnode->ops != &socket_ops) {
        file_release(file);
        *err = -ENOTSOCK;
        return nullptr;
    }
    *file_out = file;
    return state_of(file->vnode);
}

[[nodiscard]] static bool nonblocking_inet(const File *file, int flags)
{
    return (file->flags & O_NONBLOCK) != 0 || (flags & MSG_DONTWAIT) != 0;
}

// Lets the network stack run and gives up the CPU for a tick. The receive
// path is net_poll(): the idle loop drives it, and so does a waiter, so a
// busy core cannot starve its own reply.
static void wait_a_tick()
{
    net_poll();
    scheduler_sleep(1);
}

[[nodiscard]] static uint64_t deadline_after(uint64_t ms)
{
    if (ms == 0)
        return 0; // no timeout
    const uint64_t freq = timer_get_frequency();
    return timer_get_ticks() + (ms * freq + 999) / 1000 + 1;
}

// Polls `ready` until it holds. Returns 0, -EAGAIN for a non-blocking call
// or an expired timeout, -EINTR for a pending signal.
[[nodiscard]] static int64_t wait_until(ReadyFn ready, SocketState *st, bool nonblock, uint64_t deadline)
{
    while (!ready(st)) {
        if (nonblock)
            return -EAGAIN;
        if (scheduler_signal_pending(process_get_current()))
            return -EINTR;
        if (deadline != 0 && static_cast<int64_t>(timer_get_ticks() - deadline) >= 0)
            return -EAGAIN;
        wait_a_tick();
    }
    return 0;
}

[[nodiscard]] static bool stream_readable(SocketState *st)
{
    return tcp_has_data(st->index) || tcp_at_eof(st->index) || tcp_dead_reason(st->index) != TCP_DEAD_NONE ||
           !tcp_slot_in_use(st->index);
}

[[nodiscard]] static bool stream_writable(SocketState *st)
{
    return tcp_send_space(st->index) != 0 || tcp_dead_reason(st->index) != TCP_DEAD_NONE ||
           !tcp_slot_in_use(st->index) || (tcp_at_eof(st->index) && tcp_get_state(st->index) != TCP_CLOSE_WAIT);
}

// The stream is over for good once both ends closed it: the peer's FIN
// arrived and the state moved past CLOSE_WAIT, where only the peer did.
[[nodiscard]] static bool stream_finished(SocketState *st)
{
    return tcp_at_eof(st->index) && tcp_get_state(st->index) != TCP_CLOSE_WAIT;
}

// Carries the slot's state over to the descriptor's: the outcome of a
// handshake that was started without waiting for it.
static void stream_sync(SocketState *st)
{
    if (!st->connecting)
        return;
    if (tcp_get_state(st->index) == TCP_ESTABLISHED) {
        st->connecting = false;
        st->connected = true;
    } else if (tcp_dead_reason(st->index) == TCP_DEAD_RESET) {
        st->connecting = false;
        st->error = ECONNREFUSED;
    } else if (tcp_dead_reason(st->index) != TCP_DEAD_NONE || !tcp_slot_in_use(st->index)) {
        st->connecting = false;
        st->error = ETIMEDOUT;
    }
}

// A write on a stream nobody reads any more. send() raises SIGPIPE unless
// the caller opted out (write() never can).
[[nodiscard]] static int64_t broken_pipe(bool nosignal)
{
    if (!nosignal)
        signal_send_current(SIGPIPE);
    return -EPIPE;
}

[[nodiscard]] static int64_t stream_recv(SocketState *st, void *buf, size_t len, bool nonblock)
{
    if (len == 0)
        return 0;
    stream_sync(st);
    const uint64_t deadline = deadline_after(st->rcv_timeout_ms);

    for (;;) {
        if (st->shut_read || st->at_eof)
            return 0;
        switch (tcp_dead_reason(st->index)) {
            case TCP_DEAD_RESET:
                return -ECONNRESET;
            case TCP_DEAD_TIMEOUT:
                return -ETIMEDOUT;
            case TCP_DEAD_CLOSED:
                st->at_eof = true; // a finished close timed out of TIME_WAIT
                return 0;
            case TCP_DEAD_NONE:
                break;
        }
        // A stream that never connected, or is still connecting, has
        // nothing to receive.
        if (!st->connected)
            return -ENOTCONN;

        if (tcp_has_data(st->index)) {
            const int n = tcp_recv(st->index, buf, static_cast<uint16_t>(len < k_max_chunk ? len : k_max_chunk));
            if (n > 0)
                return n;
            continue; // a concurrent reader took it: look again
        }
        if (tcp_at_eof(st->index) || !tcp_slot_in_use(st->index)) {
            st->at_eof = true; // the peer closed its end
            return 0;
        }

        const int64_t waited = wait_until(stream_readable, st, nonblock, deadline);
        if (waited != 0)
            return waited;
    }
}

[[nodiscard]] static int64_t stream_send(SocketState *st, const void *buf, size_t len, bool nonblock, bool nosignal)
{
    if (len == 0)
        return 0;
    stream_sync(st);
    if (!st->connected) {
        if (st->error != 0)
            return -st->error;
        return st->connecting ? -EAGAIN : -ENOTCONN;
    }

    for (;;) {
        if (st->shut_write)
            return broken_pipe(nosignal);
        switch (tcp_dead_reason(st->index)) {
            case TCP_DEAD_RESET:
                return -ECONNRESET;
            case TCP_DEAD_TIMEOUT:
                return -ETIMEDOUT;
            case TCP_DEAD_CLOSED:
                return broken_pipe(nosignal);
            case TCP_DEAD_NONE:
                break;
        }

        // Never more than the ring can take, so the stack does not block.
        const size_t space = tcp_send_space(st->index);
        if (space == 0) {
            if (stream_finished(st) || !tcp_slot_in_use(st->index))
                return broken_pipe(nosignal); // the peer is gone and our end is closed
            const int64_t waited = wait_until(stream_writable, st, nonblock, 0);
            if (waited != 0)
                return waited;
            continue;
        }
        const size_t chunk = len < space ? (len < k_max_chunk ? len : k_max_chunk) : space;
        const int n = tcp_send(st->index, buf, static_cast<uint16_t>(chunk));
        if (n > 0)
            return n;
    }
}

[[nodiscard]] static int64_t dgram_sendto(SocketState *st, const void *buf, size_t len, const struct sockaddr *dest,
                                          socklen_t dest_len)
{
    if (len > 65507)
        return -EMSGSIZE; // the largest UDP datagram
    if (st->shut_write)
        return -EPIPE;

    uint32_t ip = st->dgram_ip;
    uint16_t port = st->dgram_port;
    if (dest) {
        const int64_t err = parse_inet(dest, dest_len, &ip, &port);
        if (err < 0)
            return err;
    } else if (!st->dgram_connected) {
        return -EDESTADDRREQ;
    }

    if (!udp_sendto(st->index, ip, port, buf, static_cast<uint16_t>(len)))
        return -EHOSTUNREACH;
    return static_cast<int64_t>(len);
}

[[nodiscard]] static int64_t dgram_recvfrom(SocketState *st, void *buf, size_t len, bool nonblock,
                                            struct sockaddr *source, socklen_t *source_len)
{
    const uint64_t deadline = deadline_after(st->rcv_timeout_ms);
    for (;;) {
        if (st->shut_read)
            return 0;
        if (udp_has_packet(st->index)) {
            uint32_t ip = 0;
            uint16_t port = 0;
            const uint16_t room = static_cast<uint16_t>(len < k_max_chunk ? len : k_max_chunk);
            const int n = udp_recvfrom(st->index, buf, room, &ip, &port);
            if (n < 0)
                return -EINVAL;
            fill_inet(source, source_len, ip, port);
            return n;
        }
        const int64_t waited =
            wait_until([](SocketState *s) { return udp_has_packet(s->index); }, st, nonblock, deadline);
        if (waited != 0)
            return waited;
    }
}

// ---- The descriptor's file operations ------------------------------------------

int64_t socket_read(VNode *node, void *buf, uint64_t size, uint64_t, File *file)
{
    SocketState *st = state_of(node);
    if (st->domain == AF_UNIX)
        return unix_recvmsg(st, buf, static_cast<size_t>(size), nonblocking_inet(file, 0) ? MSG_DONTWAIT : 0, nullptr,
                            nullptr, nullptr, nullptr, nullptr);
    if (st->type == SOCK_STREAM)
        return stream_recv(st, buf, static_cast<size_t>(size), nonblocking_inet(file, 0));
    return dgram_recvfrom(st, buf, static_cast<size_t>(size), nonblocking_inet(file, 0), nullptr, nullptr);
}

int64_t socket_write(VNode *node, const void *buf, uint64_t size, uint64_t, File *file)
{
    SocketState *st = state_of(node);
    if (st->domain == AF_UNIX)
        return unix_sendmsg(st, buf, static_cast<size_t>(size), nonblocking_inet(file, 0) ? MSG_DONTWAIT : 0, nullptr,
                            0, nullptr, 0);
    if (st->type == SOCK_STREAM)
        return stream_send(st, buf, static_cast<size_t>(size), nonblocking_inet(file, 0), false);
    return dgram_sendto(st, buf, static_cast<size_t>(size), nullptr, 0);
}

int socket_poll(VNode *node, File *, uint32_t events, uint32_t *revents)
{
    SocketState *st = state_of(node);
    if (st->domain == AF_UNIX)
        return unix_poll(st, events, revents);
    uint32_t ready = 0;

    if (st->type == SOCK_DGRAM) {
        if (st->shut_read || udp_has_packet(st->index))
            ready |= EPOLLIN;
        ready |= EPOLLOUT;
    } else {
        stream_sync(st);
        const uint8_t dead = tcp_dead_reason(st->index);
        const bool gone = dead != TCP_DEAD_NONE || !tcp_slot_in_use(st->index);
        if (st->listening) {
            if (tcp_accept(st->index) >= 0)
                ready |= EPOLLIN;
            if (gone)
                ready |= EPOLLHUP;
        } else {
            if (st->shut_read || st->at_eof || stream_readable(st))
                ready |= EPOLLIN;
            if (gone || stream_finished(st))
                ready |= EPOLLHUP;
            if (st->error != 0 || dead == TCP_DEAD_RESET || dead == TCP_DEAD_TIMEOUT)
                ready |= EPOLLERR;
            if (st->connected && !st->shut_write && tcp_send_space(st->index) != 0)
                ready |= EPOLLOUT;
        }
    }
    *revents = ready & events;
    return 0;
}

void socket_close(VNode *node)
{
    SocketState *st = state_of(node);
    if (!st)
        return;
    node->fs_data = nullptr;
    if (st->domain == AF_UNIX)
        unix_socket_close(st->unix);
    else if (st->type == SOCK_STREAM)
        tcp_close(st->index);
    else
        udp_close(st->index);
    free(st);
}

static void release_backend(int domain, int type, int index, UnixSocket *unix)
{
    if (domain == AF_UNIX)
        unix_socket_close(unix);
    else if (type == SOCK_STREAM)
        tcp_close(index);
    else
        udp_close(index);
}

// Installs a descriptor over a socket slot. `file_flags` are O_NONBLOCK and
// friends for the open file; *state_out receives the new socket's state
// (already installed, so nothing else can see it first). Returns the
// descriptor or -errno, leaving the slot released.
[[nodiscard]] static int64_t install_socket(int domain, int type, int index, UnixSocket *unix, uint32_t file_flags,
                                            bool cloexec, SocketState **state_out)
{
    auto *st = static_cast<SocketState *>(malloc(sizeof(SocketState)));
    if (!st) {
        release_backend(domain, type, index, unix);
        return -ENOMEM;
    }
    kstring::zero_memory(st, sizeof(*st));
    st->domain = domain;
    st->type = type;
    st->protocol = domain == AF_UNIX ? 0 : (type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP);
    st->index = index;
    st->unix = unix;

    VNode *node = vfs_create_vnode(vfs_next_device_id(), 0, false, &socket_ops, st);
    if (node) {
        node->mode = S_IFSOCK | 0600;
        File *file = file_create(node, O_RDWR | file_flags); // takes over the node reference
        if (file) {
            const int fd = fd_install(file, 0, cloexec);
            file_release(file); // a failed install also releases the slot and the state
            *state_out = st;
            return fd;
        }
        vfs_close_vnode(node); // closes the slot and frees the state
        return -ENOMEM;
    }
    free(st);
    release_backend(domain, type, index, unix);
    return -ENOMEM;
}

[[nodiscard]] static int64_t timeout_from_timeval(const void *value, socklen_t len, uint64_t *ms)
{
    if (!value || len < static_cast<socklen_t>(sizeof(Timeval)))
        return -EINVAL;
    const auto *tv = static_cast<const Timeval *>(value);
    if (tv->tv_sec < 0 || tv->tv_usec < 0 || tv->tv_usec >= 1000000)
        return -EINVAL;
    *ms = static_cast<uint64_t>(tv->tv_sec) * 1000 + static_cast<uint64_t>(tv->tv_usec) / 1000;
    return 0;
}

} // namespace

[[nodiscard]] bool socket_file_is_unix(File *file)
{
    return file && file->vnode && file->vnode->ops == &socket_ops && state_of(file->vnode)->domain == AF_UNIX;
}

[[nodiscard]] SocketState *socket_lookup(int fd, File **file_out, int *err)
{
    return lookup_inet(fd, file_out, err);
}

[[nodiscard]] bool socket_nonblocking(const File *file, int flags)
{
    return nonblocking_inet(file, flags);
}

[[nodiscard]] int64_t socket_install(int domain, int type, int index, UnixSocket *unix, uint32_t file_flags,
                                     bool cloexec, SocketState **state_out)
{
    return install_socket(domain, type, index, unix, file_flags, cloexec, state_out);
}

// ---- Socket calls ---------------------------------------------------------------

[[nodiscard]] int64_t sockfd_create(int domain, int type, int protocol)
{
    const int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (domain != AF_INET && domain != AF_UNIX)
        return -EAFNOSUPPORT;
    if (base != SOCK_STREAM && base != SOCK_DGRAM)
        return -ESOCKTNOSUPPORT;
    if (protocol != 0 && (domain == AF_UNIX || protocol != (base == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP)))
        return -EPROTONOSUPPORT;

    const uint32_t file_flags = (type & SOCK_NONBLOCK) != 0 ? O_NONBLOCK : 0u;
    const bool cloexec = (type & SOCK_CLOEXEC) != 0;
    if (domain == AF_UNIX) {
        UnixSocket *unix = unix_socket_create(base);
        if (!unix)
            return -ENOMEM;
        SocketState *st = nullptr;
        return socket_install(AF_UNIX, base, -1, unix, file_flags, cloexec, &st);
    }

    const int index = base == SOCK_STREAM ? tcp_socket() : udp_socket();
    if (index < 0)
        return -ENFILE; // the stack's table is full
    if (base == SOCK_STREAM)
        tcp_own(index);

    SocketState *st = nullptr;
    return install_socket(AF_INET, base, index, nullptr, file_flags, cloexec, &st);
}

[[nodiscard]] int64_t sockfd_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    if (st->domain == AF_UNIX) {
        const int64_t result = unix_bind(st, addr, len);
        file_release(file);
        return result;
    }

    uint32_t ip = 0;
    uint16_t port = 0;
    int64_t result = parse_inet(addr, len, &ip, &port);
    (void)ip; // the machine has one interface: the address is its own
    if (result >= 0) {
        if (st->type == SOCK_STREAM) {
            if (port == 0)
                port = tcp_ephemeral_port();
            result = port != 0 && tcp_bind(st->index, port) ? 0 : (port == 0 ? -EADDRNOTAVAIL : -EADDRINUSE);
        } else if (port == 0) {
            result = 0; // an unbound datagram socket picks a port on first use
        } else {
            result = udp_bind(st->index, port) ? 0 : -EADDRINUSE;
        }
    }
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    if (st->domain == AF_UNIX) {
        const int64_t result = unix_connect(st, addr, len, nonblocking_inet(file, 0));
        file_release(file);
        return result;
    }

    uint32_t ip = 0;
    uint16_t port = 0;
    int64_t result = parse_inet(addr, len, &ip, &port);
    if (result >= 0 && st->type == SOCK_DGRAM) {
        // A datagram socket only gets a default destination.
        st->dgram_connected = true;
        st->dgram_ip = ip;
        st->dgram_port = port;
    } else if (result >= 0) {
        stream_sync(st);
        if (st->listening || st->connected) {
            result = -EISCONN;
        } else if (st->connecting) {
            result = -EALREADY;
        } else if (!tcp_connect_start(st->index, ip, port)) {
            result = -ENETUNREACH; // no route to the peer
        } else {
            st->connecting = true;
            st->error = 0;
            st->at_eof = false;
            if (nonblocking_inet(file, 0)) {
                result = -EINPROGRESS; // poll reports EPOLLOUT, or EPOLLERR and SO_ERROR
            } else {
                bool refused = false; // the peer reset the handshake: nothing listens there
                if (tcp_connect_wait(st->index, &refused)) {
                    st->connecting = false;
                    st->connected = true;
                    result = 0;
                } else {
                    st->connecting = false;
                    result = refused ? -ECONNREFUSED : -ETIMEDOUT;
                }
            }
        }
    }
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_listen(int fd, int backlog)
{
    (void)backlog; // the listener takes every connection the table can hold
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    if (st->domain == AF_UNIX) {
        const int64_t result = unix_listen(st, backlog);
        file_release(file);
        return result;
    }
    if (st->type != SOCK_STREAM) {
        file_release(file);
        return -EOPNOTSUPP;
    }
    const bool ok = tcp_listen(st->index);
    st->listening = ok;
    file_release(file);
    return ok ? 0 : -EINVAL; // not bound
}

[[nodiscard]] int64_t sockfd_accept(int fd, struct sockaddr *addr, socklen_t *len, int flags)
{
    if ((flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != 0)
        return -EINVAL;
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    if (st->domain == AF_UNIX) {
        const int64_t result = unix_accept(st, addr, len, flags, nonblocking_inet(file, 0));
        file_release(file);
        return result;
    }
    if (st->type != SOCK_STREAM || !st->listening) {
        file_release(file);
        return -EINVAL;
    }

    const uint64_t deadline = deadline_after(st->rcv_timeout_ms);
    int64_t result = 0;
    for (;;) {
        if (!tcp_slot_in_use(st->index)) {
            result = -EINVAL;
            break;
        }
        const int child = tcp_accept(st->index);
        if (child >= 0) {
            tcp_own(child);
            if (tcp_slot_in_use(child)) {
                uint32_t ip = 0;
                uint16_t port = 0;
                tcp_get_peer(child, &ip, &port);
                fill_inet(addr, len, ip, port);
                SocketState *accepted = nullptr;
                result =
                    install_socket(AF_INET, SOCK_STREAM, child, nullptr, (flags & SOCK_NONBLOCK) != 0 ? O_NONBLOCK : 0u,
                                   (flags & SOCK_CLOEXEC) != 0, &accepted);
                if (result >= 0)
                    accepted->connected = true;
                break;
            }
            continue; // the peer reset it just as it was taken
        }
        result = wait_until([](SocketState *s) { return tcp_accept(s->index) >= 0 || !tcp_slot_in_use(s->index); }, st,
                            nonblocking_inet(file, 0), deadline);
        if (result != 0)
            break;
        if (!tcp_slot_in_use(st->index)) {
            result = -EINVAL;
            break;
        }
    }
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *dest,
                                    socklen_t dest_len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;

    int64_t result;
    if (st->domain == AF_UNIX) {
        result = unix_sendmsg(st, buf, len, nonblocking_inet(file, flags) ? (flags | MSG_DONTWAIT) : flags, dest,
                              dest_len, nullptr, 0);
    } else if (st->type != SOCK_STREAM) {
        result = dgram_sendto(st, buf, len, dest, dest_len);
    } else if (dest) {
        result = -EISCONN; // already connected: a destination makes no sense
    } else {
        result = stream_send(st, buf, len, nonblocking_inet(file, flags), (flags & MSG_NOSIGNAL) != 0);
    }
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *source,
                                      socklen_t *source_len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;

    const int64_t result =
        st->domain == AF_UNIX
            ? unix_recvmsg(st, buf, len, nonblocking_inet(file, flags) ? (flags | MSG_DONTWAIT) : flags, source,
                           source_len, nullptr, nullptr, nullptr)
            : (st->type == SOCK_STREAM
                   ? stream_recv(st, buf, len, nonblocking_inet(file, flags))
                   : dgram_recvfrom(st, buf, len, nonblocking_inet(file, flags), source, source_len));
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_sendmsg(int fd, const void *buf, size_t len, int flags, const struct sockaddr *dest,
                                     socklen_t dest_len, const void *control, size_t control_len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    int64_t result;
    if (st->domain == AF_UNIX)
        result = unix_sendmsg(st, buf, len, nonblocking_inet(file, flags) ? (flags | MSG_DONTWAIT) : flags, dest,
                              dest_len, control, control_len);
    else if (control_len != 0)
        result = -EOPNOTSUPP;
    else if (st->type != SOCK_STREAM)
        result = dgram_sendto(st, buf, len, dest, dest_len);
    else if (dest)
        result = -EISCONN;
    else
        result = stream_send(st, buf, len, nonblocking_inet(file, flags), (flags & MSG_NOSIGNAL) != 0);
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_recvmsg(int fd, void *buf, size_t len, int flags, struct sockaddr *source,
                                     socklen_t *source_len, void *control, size_t *control_len, int *message_flags)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    int64_t result;
    if (st->domain == AF_UNIX) {
        result = unix_recvmsg(st, buf, len, nonblocking_inet(file, flags) ? (flags | MSG_DONTWAIT) : flags, source,
                              source_len, control, control_len, message_flags);
    } else {
        if (control_len)
            *control_len = 0;
        if (message_flags)
            *message_flags = 0;
        result = st->type == SOCK_STREAM
                     ? stream_recv(st, buf, len, nonblocking_inet(file, flags))
                     : dgram_recvfrom(st, buf, len, nonblocking_inet(file, flags), source, source_len);
    }
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_shutdown(int fd, int how)
{
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR)
        return -EINVAL;
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;

    int64_t result = 0;
    if (st->domain == AF_UNIX) {
        result = unix_shutdown(st, how);
    } else if (st->type == SOCK_STREAM) {
        stream_sync(st);
        if (!st->connected)
            result = -ENOTCONN;
    }
    if (result == 0) {
        if (how != SHUT_RD) {
            st->shut_write = true;
            if (st->domain == AF_INET && st->type == SOCK_STREAM)
                tcp_shutdown_send(st->index); // the FIN follows the buffered data
        }
        if (how != SHUT_WR)
            st->shut_read = true;
    }
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_getsockname(int fd, struct sockaddr *addr, socklen_t *len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    if (st->domain == AF_UNIX) {
        unix_getsockname(st, addr, len);
        file_release(file);
        return 0;
    }
    const uint16_t port = st->type == SOCK_STREAM ? tcp_local_port(st->index) : udp_local_port(st->index);
    fill_inet(addr, len, net_get_ip(), port);
    file_release(file);
    return 0;
}

[[nodiscard]] int64_t sockfd_getpeername(int fd, struct sockaddr *addr, socklen_t *len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    if (st->domain == AF_UNIX) {
        const int64_t result = unix_getpeername(st, addr, len);
        file_release(file);
        return result;
    }

    int64_t result = 0;
    uint32_t ip = 0;
    uint16_t port = 0;
    if (st->type != SOCK_STREAM) {
        if (st->dgram_connected) {
            ip = st->dgram_ip;
            port = st->dgram_port;
        } else {
            result = -ENOTCONN;
        }
    } else {
        stream_sync(st);
        if (st->connected)
            tcp_get_peer(st->index, &ip, &port);
        else
            result = -ENOTCONN;
    }
    if (result == 0)
        fill_inet(addr, len, ip, port);
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_setsockopt(int fd, int level, int optname, const void *value, socklen_t len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    if (level != SOL_SOCKET) {
        file_release(file);
        return -ENOPROTOOPT;
    }

    int64_t result = 0;
    switch (optname) {
        case SO_RCVTIMEO:
            result = timeout_from_timeval(value, len, &st->rcv_timeout_ms);
            break;
        case SO_REUSEADDR:
        case SO_KEEPALIVE:
        case SO_BROADCAST:
            // Accepted and assumed: the stack keeps every connection alive by
            // retransmission and lets any user send broadcasts.
            if (!value || len < static_cast<socklen_t>(sizeof(int)))
                result = -EINVAL;
            break;
        default:
            result = -ENOPROTOOPT;
            break;
    }
    file_release(file);
    return result;
}

[[nodiscard]] int64_t sockfd_getsockopt(int fd, int level, int optname, void *value, socklen_t *len)
{
    File *file = nullptr;
    int err = 0;
    SocketState *st = lookup_inet(fd, &file, &err);
    if (!st)
        return err;
    if (level != SOL_SOCKET) {
        file_release(file);
        return -ENOPROTOOPT;
    }
    if (!value || !len || *len < static_cast<socklen_t>(sizeof(int))) {
        file_release(file);
        return -EINVAL;
    }
    if (st->domain == AF_INET && st->type == SOCK_STREAM)
        stream_sync(st);

    // Every option answers an int, except SO_RCVTIMEO, which answers the
    // timeval it was set with.
    Timeval tv = {};
    int answer = 0;
    size_t size = sizeof(answer);
    const void *out = &answer;
    int64_t result = 0;
    switch (optname) {
        case SO_TYPE:
            answer = st->type;
            break;
        case SO_ERROR:
            answer = st->error; // read once
            st->error = 0;
            break;
        case SO_ACCEPTCONN:
            answer = st->listening ? 1 : 0;
            break;
        case SO_DOMAIN:
            answer = st->domain;
            break;
        case SO_PROTOCOL:
            answer = st->protocol;
            break;
        case SO_RCVTIMEO:
            tv.tv_sec = static_cast<int64_t>(st->rcv_timeout_ms / 1000);
            tv.tv_usec = static_cast<int64_t>((st->rcv_timeout_ms % 1000) * 1000);
            size = sizeof(tv);
            out = &tv;
            break;
        default:
            result = -ENOPROTOOPT;
            break;
    }
    if (result == 0) {
        kstring::memcpy(value, out, *len < size ? *len : size);
        *len = static_cast<socklen_t>(size);
    }
    file_release(file);
    return result;
}
