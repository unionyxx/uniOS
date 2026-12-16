#pragma once

#include <kernel/fs/vfs.h>
#include <kernel/net/sockfd.h>

struct UnixSocket;

// One open socket description. INET uses `index` for its protocol slot;
// AF_UNIX owns a heap object with explicit namespace and queue references.
struct SocketState
{
    int domain;
    int type;
    int protocol;
    int index;
    UnixSocket *unix;
    bool shut_read;
    bool shut_write;

    // INET stream state.
    bool connecting;
    bool connected;
    bool listening;
    bool at_eof;
    int error;

    uint64_t rcv_timeout_ms;

    // INET datagram default destination.
    bool dgram_connected;
    uint32_t dgram_ip;
    uint16_t dgram_port;
};

[[nodiscard]] bool socket_file_is_unix(File *file);
[[nodiscard]] SocketState *socket_lookup(int fd, File **file_out, int *err);
[[nodiscard]] bool socket_nonblocking(const File *file, int flags);
[[nodiscard]] int64_t socket_install(int domain, int type, int index, UnixSocket *unix, uint32_t file_flags,
                                     bool cloexec, SocketState **state_out);

[[nodiscard]] UnixSocket *unix_socket_create(int type);
void unix_socket_ref(UnixSocket *socket);
void unix_socket_unref(UnixSocket *socket);
void unix_socket_close(UnixSocket *socket);
[[nodiscard]] int64_t unix_bind(SocketState *state, const struct sockaddr *addr, socklen_t len);
[[nodiscard]] int64_t unix_connect(SocketState *state, const struct sockaddr *addr, socklen_t len, bool nonblock);
[[nodiscard]] int64_t unix_listen(SocketState *state, int backlog);
[[nodiscard]] int64_t unix_accept(SocketState *state, struct sockaddr *addr, socklen_t *len, int flags, bool nonblock);
[[nodiscard]] int64_t unix_sendmsg(SocketState *state, const void *buf, size_t len, int flags,
                                   const struct sockaddr *dest, socklen_t dest_len, const void *control,
                                   size_t control_len);
[[nodiscard]] int64_t unix_recvmsg(SocketState *state, void *buf, size_t len, int flags, struct sockaddr *source,
                                   socklen_t *source_len, void *control, size_t *control_len, int *message_flags);
int unix_poll(SocketState *state, uint32_t events, uint32_t *revents);
[[nodiscard]] int64_t unix_shutdown(SocketState *state, int how);
void unix_getsockname(SocketState *state, struct sockaddr *addr, socklen_t *len);
[[nodiscard]] int64_t unix_getpeername(SocketState *state, struct sockaddr *addr, socklen_t *len);
