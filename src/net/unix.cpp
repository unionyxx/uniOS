// Local stream and datagram sockets. The syscall layer supplies kernel
// buffers; this file owns addresses, bounded queues and SCM_RIGHTS references.
#include <kernel/fs/unixfs.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/sync/spinlock.h>
#include <kernel/time/timer.h>
#include <libk/kstring.h>
#include <sys/un.h>
#include <uapi/errno.h>
#include <uapi/fcntl.h>
#include <uapi/signal.h>

#include "socket_internal.h"

namespace {

constexpr size_t k_queue_bytes = 65536;
constexpr size_t k_queue_messages = 128;
constexpr size_t k_max_rights = 16;
constexpr int k_max_backlog = 32;

enum class AddressKind : uint8_t
{
    Unnamed,
    Pathname,
    Abstract,
};

struct UnixAddress
{
    AddressKind kind;
    socklen_t len; // sizeof(sa_family_t) plus the exact sun_path byte count
    char path[UNIX_PATH_MAX];
};

struct UnixMessage
{
    UnixMessage *next;
    uint8_t *data;
    size_t size;
    size_t offset;
    UnixAddress source;
    size_t rights_count;
    File *rights[k_max_rights];
};

struct UnixQueue
{
    Spinlock lock;
    volatile uint32_t refs;
    UnixMessage *head;
    UnixMessage *tail;
    size_t bytes;
    size_t messages;
    bool reader_open;
    bool writer_open;
    WaitQueue data_wait;
    WaitQueue space_wait;
};

struct UnixBinding
{
    UnixBinding *next;
    UnixAddress address;
    UnixSocket *socket;
};

} // namespace

struct UnixSocket
{
    Spinlock lock;
    volatile uint32_t refs;
    int type;
    bool closed;
    bool connected;
    bool listening;
    bool owns_binding;
    size_t backlog;

    UnixAddress local;
    UnixAddress peer;
    UnixBinding *abstract_binding;

    UnixQueue *in;
    UnixQueue *out;

    // Datagram sockets retain only the destination queue, never the socket,
    // so cross-connected endpoints cannot form an ownership cycle.
    bool dgram_connected;
    UnixAddress dgram_peer;
    UnixQueue *dgram_default;

    // Pending stream children are owned by the listener until accept.
    UnixSocket *pending_next;
    UnixSocket *pending_head;
    UnixSocket *pending_tail;
    size_t pending_count;
    WaitQueue pending_data;
    WaitQueue pending_space;
};

namespace {

Spinlock g_namespace_lock = SPINLOCK_INIT;
UnixBinding *g_abstract_bindings;
uint64_t g_auto_name;

[[nodiscard]] uint64_t deadline_after(uint64_t ms)
{
    if (ms == 0)
        return 0;
    const uint64_t freq = timer_get_frequency();
    return timer_get_ticks() + (ms * freq + 999) / 1000 + 1;
}

void socket_ref(UnixSocket *socket)
{
    if (socket)
        __sync_fetch_and_add(&socket->refs, 1);
}

void message_free(UnixMessage *message)
{
    if (!message)
        return;
    for (size_t i = 0; i < message->rights_count; i++)
        file_release(message->rights[i]);
    free(message->data);
    free(message);
}

void queue_unref(UnixQueue *queue);

void socket_unref(UnixSocket *socket)
{
    if (!socket || __sync_sub_and_fetch(&socket->refs, 1) != 0)
        return;
    free(socket);
}

[[nodiscard]] UnixQueue *queue_create(uint32_t refs)
{
    auto *queue = static_cast<UnixQueue *>(malloc(sizeof(UnixQueue)));
    if (!queue)
        return nullptr;
    kstring::zero_memory(queue, sizeof(*queue));
    queue->lock = SPINLOCK_INIT;
    queue->refs = refs;
    queue->reader_open = true;
    queue->writer_open = true;
    return queue;
}

void queue_ref(UnixQueue *queue)
{
    if (queue)
        __sync_fetch_and_add(&queue->refs, 1);
}

void queue_notify(WaitQueue *wait)
{
    scheduler_note_poll_event();
    scheduler_wake_all(wait);
}

void queue_unref(UnixQueue *queue)
{
    if (!queue || __sync_sub_and_fetch(&queue->refs, 1) != 0)
        return;
    const uint64_t flags = spinlock_acquire_irqsave(&queue->lock);
    UnixMessage *messages = queue->head;
    queue->head = nullptr;
    queue->tail = nullptr;
    queue->bytes = 0;
    queue->messages = 0;
    spinlock_release_irqrestore(&queue->lock, flags);
    while (messages) {
        UnixMessage *next = messages->next;
        message_free(messages);
        messages = next;
    }
    free(queue);
}

void queue_close_reader(UnixQueue *queue)
{
    if (!queue)
        return;
    const uint64_t flags = spinlock_acquire_irqsave(&queue->lock);
    queue->reader_open = false;
    queue_notify(&queue->data_wait);
    scheduler_wake_all(&queue->space_wait);
    spinlock_release_irqrestore(&queue->lock, flags);
}

void queue_close_writer(UnixQueue *queue)
{
    if (!queue)
        return;
    const uint64_t flags = spinlock_acquire_irqsave(&queue->lock);
    queue->writer_open = false;
    queue_notify(&queue->data_wait);
    scheduler_wake_all(&queue->space_wait);
    spinlock_release_irqrestore(&queue->lock, flags);
}

[[nodiscard]] int64_t queue_wait(UnixQueue *queue, WaitQueue *wait, bool nonblock, uint64_t deadline)
{
    if (nonblock)
        return -EAGAIN;
    Process *current = process_get_current();
    if (scheduler_signal_pending(current))
        return -EINTR;
    if (deadline != 0 && static_cast<int64_t>(timer_get_ticks() - deadline) >= 0)
        return -EAGAIN;
    const bool timed = deadline != 0;
    if (timed && !scheduler_note_wake_deadline(current, deadline))
        return -ENOMEM;
    scheduler_wait(wait, &queue->lock);
    if (timed)
        scheduler_clear_wake_deadline(current);
    return 0;
}

[[nodiscard]] int64_t address_parse(const struct sockaddr *address, socklen_t len, UnixAddress *out)
{
    if (!address || len < static_cast<socklen_t>(sizeof(sa_family_t)))
        return -EINVAL;
    if (address->sa_family != AF_UNIX)
        return -EAFNOSUPPORT;
    const auto *un = reinterpret_cast<const struct sockaddr_un *>(address);
    const size_t path_len = len - sizeof(sa_family_t);
    if (path_len > UNIX_PATH_MAX)
        return -ENAMETOOLONG;
    kstring::zero_memory(out, sizeof(*out));
    out->len = len;
    if (path_len == 0) {
        out->kind = AddressKind::Unnamed;
        out->len = sizeof(sa_family_t);
        return 0;
    }
    if (un->sun_path[0] == '\0') {
        out->kind = AddressKind::Abstract;
        kstring::memcpy(out->path, un->sun_path, path_len);
        return 0;
    }

    size_t terminated = 0;
    while (terminated < path_len && un->sun_path[terminated] != '\0')
        terminated++;
    if (terminated == 0 || terminated == path_len)
        return terminated == path_len ? -ENAMETOOLONG : -EINVAL;
    out->kind = AddressKind::Pathname;
    out->len = static_cast<socklen_t>(sizeof(sa_family_t) + terminated + 1);
    kstring::memcpy(out->path, un->sun_path, terminated + 1);
    return 0;
}

void address_fill(const UnixAddress &address, struct sockaddr *out, socklen_t *len)
{
    if (!out || !len)
        return;
    sockaddr_un un = {};
    un.sun_family = AF_UNIX;
    const socklen_t full =
        address.kind == AddressKind::Unnamed ? static_cast<socklen_t>(sizeof(sa_family_t)) : address.len;
    if (full > sizeof(sa_family_t))
        kstring::memcpy(un.sun_path, address.path, full - sizeof(sa_family_t));
    const socklen_t room = *len;
    if (room != 0)
        kstring::memcpy(out, &un, room < full ? room : full);
    *len = full;
}

[[nodiscard]] bool address_equal(const UnixAddress &a, const UnixAddress &b)
{
    return a.kind == b.kind && a.len == b.len &&
           (a.len == sizeof(sa_family_t) || kstring::memcmp(a.path, b.path, a.len - sizeof(sa_family_t)) == 0);
}

void abstract_unbind(UnixSocket *socket)
{
    const uint64_t flags = spinlock_acquire_irqsave(&g_namespace_lock);
    UnixBinding *binding = socket->abstract_binding;
    if (binding) {
        UnixBinding **link = &g_abstract_bindings;
        while (*link && *link != binding)
            link = &(*link)->next;
        if (*link == binding)
            *link = binding->next;
        socket->abstract_binding = nullptr;
        socket->owns_binding = false;
    }
    spinlock_release_irqrestore(&g_namespace_lock, flags);
    if (binding) {
        free(binding);
        socket_unref(socket);
    }
}

[[nodiscard]] int64_t abstract_bind(UnixSocket *socket, const UnixAddress &address)
{
    auto *binding = static_cast<UnixBinding *>(malloc(sizeof(UnixBinding)));
    if (!binding)
        return -ENOMEM;
    kstring::zero_memory(binding, sizeof(*binding));
    binding->address = address;
    binding->socket = socket;

    const uint64_t flags = spinlock_acquire_irqsave(&g_namespace_lock);
    for (UnixBinding *it = g_abstract_bindings; it; it = it->next) {
        if (address_equal(it->address, address)) {
            spinlock_release_irqrestore(&g_namespace_lock, flags);
            free(binding);
            return -EADDRINUSE;
        }
    }
    const uint64_t socket_flags = spinlock_acquire_irqsave(&socket->lock);
    if (socket->closed || socket->local.kind != AddressKind::Unnamed) {
        spinlock_release_irqrestore(&socket->lock, socket_flags);
        spinlock_release_irqrestore(&g_namespace_lock, flags);
        free(binding);
        return socket->closed ? -ECONNREFUSED : -EINVAL;
    }
    socket->local = address;
    socket->abstract_binding = binding;
    socket->owns_binding = true;
    socket_ref(socket); // the abstract name owns this reference until close
    binding->next = g_abstract_bindings;
    g_abstract_bindings = binding;
    spinlock_release_irqrestore(&socket->lock, socket_flags);
    spinlock_release_irqrestore(&g_namespace_lock, flags);
    return 0;
}

char hex_digit(unsigned value)
{
    return static_cast<char>(value < 10 ? '0' + value : 'a' + value - 10);
}

[[nodiscard]] int64_t abstract_autobind(UnixSocket *socket)
{
    for (unsigned attempt = 0; attempt < 128; attempt++) {
        const uint64_t id = __sync_fetch_and_add(&g_auto_name, 1);
        UnixAddress address = {};
        address.kind = AddressKind::Abstract;
        address.len = static_cast<socklen_t>(sizeof(sa_family_t) + 17);
        address.path[0] = '\0';
        for (unsigned i = 0; i < 16; i++)
            address.path[1 + i] = hex_digit(static_cast<unsigned>((id >> ((15 - i) * 4)) & 0xf));
        const int64_t result = abstract_bind(socket, address);
        if (result != -EADDRINUSE)
            return result;
    }
    return -EADDRINUSE;
}

[[nodiscard]] int64_t address_resolve(const UnixAddress &address, UnixSocket **out)
{
    *out = nullptr;
    if (address.kind == AddressKind::Abstract) {
        const uint64_t flags = spinlock_acquire_irqsave(&g_namespace_lock);
        for (UnixBinding *binding = g_abstract_bindings; binding; binding = binding->next) {
            if (!address_equal(binding->address, address))
                continue;
            UnixSocket *socket = binding->socket;
            socket_ref(socket);
            spinlock_release_irqrestore(&g_namespace_lock, flags);
            *out = socket;
            return 0;
        }
        spinlock_release_irqrestore(&g_namespace_lock, flags);
        return -ECONNREFUSED;
    }
    if (address.kind != AddressKind::Pathname)
        return -ECONNREFUSED;

    Process *process = process_get_current();
    char cwd[256] = {'/', '\0'};
    if (process) {
        const uint64_t flags = spinlock_acquire_irqsave(&process->cwd_lock);
        kstring::memcpy(cwd, process->cwd, sizeof(cwd));
        cwd[sizeof(cwd) - 1] = '\0';
        spinlock_release_irqrestore(&process->cwd_lock, flags);
    }
    char resolved[512];
    vfs_resolve_relative_path(cwd, address.path, resolved);

    int err = 0;
    VNode *node = vfs_lookup_vnode_ex(resolved, &err);
    if (!node)
        return -err;
    if ((node->mode & S_IFMT) != S_IFSOCK) {
        vfs_close_vnode(node);
        return -ENOTSOCK;
    }
    if (!vfs_check_permission(node, 2)) {
        vfs_close_vnode(node);
        return -EACCES;
    }
    UnixSocket *socket = unixfs_socket_from_vnode(node);
    vfs_close_vnode(node);
    if (!socket)
        return -ENOTSOCK;
    *out = socket;
    return 0;
}

[[nodiscard]] int64_t pathname_bind(UnixSocket *socket, const UnixAddress &address)
{
    uint64_t flags = spinlock_acquire_irqsave(&socket->lock);
    if (socket->closed || socket->local.kind != AddressKind::Unnamed) {
        const int64_t result = socket->closed ? -ECONNREFUSED : -EINVAL;
        spinlock_release_irqrestore(&socket->lock, flags);
        return result;
    }
    spinlock_release_irqrestore(&socket->lock, flags);

    // VFS lookup and filesystem callbacks allocate and take their own locks;
    // never nest them inside the socket's state lock.
    const int result = vfs_create_socket(address.path, 0777, socket);
    if (result != 0)
        return result;

    flags = spinlock_acquire_irqsave(&socket->lock);
    const bool closed = socket->closed;
    if (closed || socket->local.kind != AddressKind::Unnamed) {
        spinlock_release_irqrestore(&socket->lock, flags);
        vfs_unlink(address.path);
        return closed ? -ECONNREFUSED : -EINVAL;
    }
    socket->local = address;
    spinlock_release_irqrestore(&socket->lock, flags);
    return 0;
}

void close_resources(UnixSocket *socket)
{
    const uint64_t flags = spinlock_acquire_irqsave(&socket->lock);
    if (socket->closed) {
        spinlock_release_irqrestore(&socket->lock, flags);
        return;
    }
    const int type = socket->type;
    socket->closed = true;
    socket->listening = false;
    UnixSocket *pending = socket->pending_head;
    socket->pending_head = nullptr;
    socket->pending_tail = nullptr;
    socket->pending_count = 0;
    UnixQueue *in = socket->in;
    UnixQueue *out = socket->out;
    UnixQueue *dgram_default = socket->dgram_default;
    socket->in = nullptr;
    socket->out = nullptr;
    socket->dgram_default = nullptr;
    socket->dgram_connected = false;
    scheduler_note_poll_event();
    scheduler_wake_all(&socket->pending_data);
    scheduler_wake_all(&socket->pending_space);
    spinlock_release_irqrestore(&socket->lock, flags);

    abstract_unbind(socket);
    while (pending) {
        UnixSocket *next = pending->pending_next;
        pending->pending_next = nullptr;
        unix_socket_close(pending);
        pending = next;
    }
    if (type == SOCK_STREAM) {
        queue_close_reader(in);
        queue_close_writer(out);
    } else {
        queue_close_reader(in);
    }
    queue_unref(in);
    queue_unref(out);
    queue_unref(dgram_default);
}

[[nodiscard]] int64_t destination_queue(UnixSocket *target, int type, UnixQueue **out)
{
    const uint64_t flags = spinlock_acquire_irqsave(&target->lock);
    if (target->closed || target->type != type || !target->in) {
        spinlock_release_irqrestore(&target->lock, flags);
        return -ECONNREFUSED;
    }
    UnixQueue *queue = target->in;
    queue_ref(queue);
    spinlock_release_irqrestore(&target->lock, flags);
    *out = queue;
    return 0;
}

void rights_release(File **rights, size_t count)
{
    for (size_t i = 0; i < count; i++)
        file_release(rights[i]);
}

[[nodiscard]] int64_t rights_parse(const void *control, size_t control_len, File **rights, size_t *count_out)
{
    size_t count = 0;
    if (control_len == 0) {
        *count_out = 0;
        return 0;
    }
    if (!control)
        return -EINVAL;

    msghdr msg = {};
    msg.msg_control = const_cast<void *>(control);
    msg.msg_controllen = control_len;
    for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        const size_t remaining =
            msg.msg_controllen - (reinterpret_cast<const uint8_t *>(cmsg) - reinterpret_cast<const uint8_t *>(control));
        if (cmsg->cmsg_len < sizeof(cmsghdr) || cmsg->cmsg_len > remaining)
            goto malformed;
        const size_t data_len = cmsg->cmsg_len - sizeof(cmsghdr);
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
            rights_release(rights, count);
            return -EOPNOTSUPP;
        }
        if ((data_len % sizeof(int)) != 0 || count + data_len / sizeof(int) > k_max_rights)
            goto malformed;
        const int *fds = reinterpret_cast<const int *>(CMSG_DATA(cmsg));
        const size_t n = data_len / sizeof(int);
        for (size_t i = 0; i < n; i++) {
            File *file = fd_get(fds[i]);
            if (!file) {
                rights_release(rights, count);
                return -EBADF;
            }
            // In-flight AF_UNIX references can form cycles. Reject them until
            // a mark/sweep collector exists; all other descriptions are safe.
            if (socket_file_is_unix(file)) {
                file_release(file);
                rights_release(rights, count);
                return -EOPNOTSUPP;
            }
            rights[count++] = file;
        }
    }
    *count_out = count;
    return 0;

malformed:
    rights_release(rights, count);
    return -EINVAL;
}

[[nodiscard]] int64_t broken_pipe(bool nosignal)
{
    if (!nosignal)
        signal_send_current(SIGPIPE);
    return -EPIPE;
}

[[nodiscard]] UnixMessage *message_alloc(const void *buf, size_t len, const UnixAddress &source, File **rights,
                                         size_t rights_count)
{
    auto *message = static_cast<UnixMessage *>(malloc(sizeof(UnixMessage)));
    if (!message)
        return nullptr;
    kstring::zero_memory(message, sizeof(*message));
    message->source = source;
    message->size = len;
    message->rights_count = rights_count;
    for (size_t i = 0; i < rights_count; i++)
        message->rights[i] = rights[i];
    if (len != 0) {
        message->data = static_cast<uint8_t *>(malloc(len));
        if (!message->data) {
            message->rights_count = 0;
            message_free(message);
            return nullptr;
        }
        kstring::memcpy(message->data, buf, len);
    }
    return message;
}

void queue_push_locked(UnixQueue *queue, UnixMessage *message)
{
    message->next = nullptr;
    if (queue->tail)
        queue->tail->next = message;
    else
        queue->head = message;
    queue->tail = message;
    queue->messages++;
    queue->bytes += message->size - message->offset;
    queue_notify(&queue->data_wait);
}

[[nodiscard]] UnixMessage *queue_detach_locked(UnixQueue *queue)
{
    UnixMessage *message = queue->head;
    if (!message)
        return nullptr;
    queue->head = message->next;
    if (!queue->head)
        queue->tail = nullptr;
    message->next = nullptr;
    queue->messages--;
    queue->bytes -= message->size - message->offset;
    queue_notify(&queue->space_wait);
    return message;
}

void queue_push_front_locked(UnixQueue *queue, UnixMessage *message)
{
    message->next = queue->head;
    queue->head = message;
    if (!queue->tail)
        queue->tail = message;
    queue->messages++;
    queue->bytes += message->size - message->offset;
    queue_notify(&queue->data_wait);
}

[[nodiscard]] int64_t queue_send(UnixQueue *queue, const void *buf, size_t len, const UnixAddress &source,
                                 File **rights, size_t rights_count, bool datagram, bool nonblock, bool nosignal)
{
    for (;;) {
        const uint64_t flags = spinlock_acquire_irqsave(&queue->lock);
        if (!queue->reader_open) {
            spinlock_release_irqrestore(&queue->lock, flags);
            return datagram ? -ECONNREFUSED : broken_pipe(nosignal);
        }
        size_t chunk = len;
        if (!datagram && chunk > k_queue_bytes)
            chunk = k_queue_bytes;
        const bool room = queue->messages < k_queue_messages && queue->bytes < k_queue_bytes &&
                          (datagram ? len <= k_queue_bytes - queue->bytes : true);
        if (room) {
            if (!datagram && chunk > k_queue_bytes - queue->bytes)
                chunk = k_queue_bytes - queue->bytes;
            spinlock_release_irqrestore(&queue->lock, flags);

            UnixMessage *message = message_alloc(buf, chunk, source, rights, rights_count);
            if (!message)
                return -ENOMEM;
            const uint64_t retry_flags = spinlock_acquire_irqsave(&queue->lock);
            const bool still_room =
                queue->reader_open && queue->messages < k_queue_messages && chunk <= k_queue_bytes - queue->bytes;
            if (still_room) {
                queue_push_locked(queue, message);
                spinlock_release_irqrestore(&queue->lock, retry_flags);
                return static_cast<int64_t>(chunk);
            }
            spinlock_release_irqrestore(&queue->lock, retry_flags);
            message->rights_count = 0;
            message_free(message);
            continue;
        }

        const int64_t waited = queue_wait(queue, &queue->space_wait, nonblock, 0);
        if (waited != 0) {
            spinlock_release_irqrestore(&queue->lock, flags);
            return waited;
        }
        spinlock_release_irqrestore(&queue->lock, flags);
    }
}

// Install as many whole descriptors as fit. `rights` contains owned local
// references in every case except EMFILE/error, where ownership is unchanged.
[[nodiscard]] int64_t rights_deliver(File **rights, size_t count, void *control, size_t *control_len, bool cloexec,
                                     int *message_flags)
{
    if (count == 0) {
        if (control_len)
            *control_len = 0;
        return 0;
    }
    const size_t room = control && control_len ? *control_len : 0;
    size_t fit = 0;
    if (room >= CMSG_LEN(0))
        fit = (room - CMSG_LEN(0)) / sizeof(int);
    if (fit > count)
        fit = count;

    int installed[k_max_rights];
    if (fit != 0) {
        const int result = fd_install_files(rights, fit, 0, cloexec, installed);
        if (result < 0)
            return result;
    }
    rights_release(rights, count);

    if (fit != 0) {
        cmsghdr *cmsg = static_cast<cmsghdr *>(control);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(fit * sizeof(int));
        kstring::memcpy(CMSG_DATA(cmsg), installed, fit * sizeof(int));
        *control_len = cmsg->cmsg_len;
    } else if (control_len) {
        *control_len = 0;
    }
    if (fit != count && message_flags)
        *message_flags |= MSG_CTRUNC;
    return 0;
}

void rights_duplicate(UnixMessage *message, File **rights)
{
    for (size_t i = 0; i < message->rights_count; i++) {
        rights[i] = message->rights[i];
        file_ref(rights[i]);
    }
}

[[nodiscard]] int64_t receive_one(UnixQueue *queue, void *buf, size_t len, int flags, bool datagram,
                                  struct sockaddr *source, socklen_t *source_len, void *control, size_t *control_len,
                                  int *message_flags, uint64_t *returned_size)
{
    const bool peek = (flags & MSG_PEEK) != 0;
    const bool ancillary = control_len != nullptr;
    const uint64_t lock_flags = spinlock_acquire_irqsave(&queue->lock);
    UnixMessage *message = queue->head;
    if (!message) {
        spinlock_release_irqrestore(&queue->lock, lock_flags);
        return -EAGAIN;
    }
    const size_t remaining = message->size - message->offset;
    const size_t copied = len < remaining ? len : remaining;
    const UnixAddress message_source = message->source;
    if (!peek)
        message = queue_detach_locked(queue);
    spinlock_release_irqrestore(&queue->lock, lock_flags);

    if (message->rights_count != 0 && ancillary) {
        File *rights[k_max_rights];
        const size_t count = message->rights_count;
        if (peek)
            rights_duplicate(message, rights);
        else {
            for (size_t i = 0; i < count; i++)
                rights[i] = message->rights[i];
        }
        const int64_t delivered =
            rights_deliver(rights, count, control, control_len, (flags & MSG_CMSG_CLOEXEC) != 0, message_flags);
        if (delivered < 0) {
            if (peek) {
                rights_release(rights, count);
            } else {
                const uint64_t retry_flags = spinlock_acquire_irqsave(&queue->lock);
                queue_push_front_locked(queue, message);
                spinlock_release_irqrestore(&queue->lock, retry_flags);
            }
            return delivered;
        }
        if (!peek)
            message->rights_count = 0;
    } else if (control_len) {
        *control_len = 0;
    }

    if (copied != 0)
        kstring::memcpy(buf, message->data + message->offset, copied);
    if (datagram) {
        address_fill(message_source, source, source_len);
        if (remaining > copied) {
            if (message_flags)
                *message_flags |= MSG_TRUNC;
            *returned_size = (flags & MSG_TRUNC) != 0 ? remaining : copied;
        } else {
            *returned_size = copied;
        }
    } else {
        *returned_size = copied;
    }

    if (!peek) {
        if (datagram || copied == remaining) {
            message_free(message);
        } else {
            message->offset += copied;
            const uint64_t requeue_flags = spinlock_acquire_irqsave(&queue->lock);
            queue_push_front_locked(queue, message);
            spinlock_release_irqrestore(&queue->lock, requeue_flags);
        }
    }
    return 0;
}

} // namespace

void unix_socket_ref(UnixSocket *socket)
{
    socket_ref(socket);
}

void unix_socket_unref(UnixSocket *socket)
{
    socket_unref(socket);
}

[[nodiscard]] UnixSocket *unix_socket_create(int type)
{
    auto *socket = static_cast<UnixSocket *>(malloc(sizeof(UnixSocket)));
    if (!socket)
        return nullptr;
    kstring::zero_memory(socket, sizeof(*socket));
    socket->lock = SPINLOCK_INIT;
    socket->refs = 1;
    socket->type = type;
    socket->local.kind = AddressKind::Unnamed;
    socket->local.len = sizeof(sa_family_t);
    socket->peer.kind = AddressKind::Unnamed;
    socket->peer.len = sizeof(sa_family_t);
    if (type == SOCK_DGRAM) {
        socket->in = queue_create(1);
        if (!socket->in) {
            free(socket);
            return nullptr;
        }
    }
    return socket;
}

void unix_socket_close(UnixSocket *socket)
{
    if (!socket)
        return;
    close_resources(socket);
    socket_unref(socket);
}

[[nodiscard]] int64_t unix_bind(SocketState *state, const struct sockaddr *addr, socklen_t len)
{
    UnixAddress address;
    const int64_t parsed = address_parse(addr, len, &address);
    if (parsed < 0)
        return parsed;
    if (address.kind == AddressKind::Unnamed)
        return -EINVAL;
    if (address.kind == AddressKind::Pathname)
        return pathname_bind(state->unix, address);
    return abstract_bind(state->unix, address);
}

[[nodiscard]] int64_t unix_listen(SocketState *state, int backlog)
{
    UnixSocket *socket = state->unix;
    const uint64_t flags = spinlock_acquire_irqsave(&socket->lock);
    if (state->type != SOCK_STREAM || socket->closed || socket->connected ||
        socket->local.kind == AddressKind::Unnamed) {
        spinlock_release_irqrestore(&socket->lock, flags);
        return -EINVAL;
    }
    if (backlog < 1)
        backlog = 1;
    if (backlog > k_max_backlog)
        backlog = k_max_backlog;
    socket->backlog = static_cast<size_t>(backlog);
    socket->listening = true;
    state->listening = true;
    spinlock_release_irqrestore(&socket->lock, flags);
    return 0;
}

[[nodiscard]] int64_t unix_connect(SocketState *state, const struct sockaddr *addr, socklen_t len, bool nonblock)
{
    UnixSocket *socket = state->unix;
    if (state->type == SOCK_DGRAM && addr && len >= static_cast<socklen_t>(sizeof(sa_family_t)) &&
        addr->sa_family == AF_UNSPEC) {
        const uint64_t flags = spinlock_acquire_irqsave(&socket->lock);
        UnixQueue *old = socket->dgram_default;
        socket->dgram_default = nullptr;
        socket->dgram_connected = false;
        socket->peer.kind = AddressKind::Unnamed;
        socket->peer.len = sizeof(sa_family_t);
        spinlock_release_irqrestore(&socket->lock, flags);
        queue_unref(old);
        return 0;
    }

    UnixAddress address;
    const int64_t parsed = address_parse(addr, len, &address);
    if (parsed < 0)
        return parsed;

    if (state->type == SOCK_DGRAM) {
        UnixSocket *target = nullptr;
        const int64_t resolved = address_resolve(address, &target);
        if (resolved < 0)
            return resolved;
        UnixQueue *destination = nullptr;
        const int64_t found = destination_queue(target, SOCK_DGRAM, &destination);
        socket_unref(target);
        if (found < 0)
            return found;
        if (socket->local.kind == AddressKind::Unnamed) {
            const int64_t bound = abstract_autobind(socket);
            if (bound < 0) {
                queue_unref(destination);
                return bound;
            }
        }
        const uint64_t flags = spinlock_acquire_irqsave(&socket->lock);
        if (socket->closed) {
            spinlock_release_irqrestore(&socket->lock, flags);
            queue_unref(destination);
            return -ECONNREFUSED;
        }
        UnixQueue *old = socket->dgram_default;
        socket->dgram_default = destination;
        socket->dgram_peer = address;
        socket->peer = address;
        socket->dgram_connected = true;
        spinlock_release_irqrestore(&socket->lock, flags);
        queue_unref(old);
        return 0;
    }

    if (state->type != SOCK_STREAM)
        return -EOPNOTSUPP;
    if (socket->connected || socket->listening)
        return socket->connected ? -EISCONN : -EINVAL;
    UnixSocket *listener = nullptr;
    const int64_t resolved = address_resolve(address, &listener);
    if (resolved < 0)
        return resolved;
    if (listener == socket || listener->type != SOCK_STREAM) {
        socket_unref(listener);
        return -ECONNREFUSED;
    }

    UnixQueue *a = queue_create(2);               // client writes, server reads
    UnixQueue *b = a ? queue_create(2) : nullptr; // server writes, client reads
    UnixSocket *server = b ? unix_socket_create(SOCK_STREAM) : nullptr;
    if (!server) {
        if (a) {
            queue_unref(a);
            queue_unref(a);
        }
        if (b) {
            queue_unref(b);
            queue_unref(b);
        }
        socket_unref(listener);
        return -ENOMEM;
    }
    server->in = a;
    server->out = b;
    server->local = listener->local;
    server->peer = socket->local;
    server->connected = true;
    socket->in = b;
    socket->out = a;
    socket->peer = listener->local;

    for (;;) {
        const uint64_t flags = spinlock_acquire_irqsave(&listener->lock);
        if (listener->closed || !listener->listening) {
            spinlock_release_irqrestore(&listener->lock, flags);
            socket_unref(listener);
            unix_socket_close(server);
            socket->in = nullptr;
            socket->out = nullptr;
            queue_close_reader(b);
            queue_close_writer(a);
            queue_unref(a);
            queue_unref(b);
            return -ECONNREFUSED;
        }
        if (listener->pending_count < listener->backlog) {
            server->pending_next = nullptr;
            if (listener->pending_tail)
                listener->pending_tail->pending_next = server;
            else
                listener->pending_head = server;
            listener->pending_tail = server;
            listener->pending_count++;
            socket->connected = true;
            state->connected = true;
            scheduler_note_poll_event();
            scheduler_wake_all(&listener->pending_data);
            spinlock_release_irqrestore(&listener->lock, flags);
            socket_unref(listener);
            return 0;
        }
        if (nonblock) {
            spinlock_release_irqrestore(&listener->lock, flags);
            socket_unref(listener);
            unix_socket_close(server);
            socket->in = nullptr;
            socket->out = nullptr;
            queue_close_reader(b);
            queue_close_writer(a);
            queue_unref(a);
            queue_unref(b);
            return -EAGAIN;
        }
        if (scheduler_signal_pending(process_get_current())) {
            spinlock_release_irqrestore(&listener->lock, flags);
            socket_unref(listener);
            unix_socket_close(server);
            socket->in = nullptr;
            socket->out = nullptr;
            queue_close_reader(b);
            queue_close_writer(a);
            queue_unref(a);
            queue_unref(b);
            return -EINTR;
        }
        scheduler_wait(&listener->pending_space, &listener->lock);
        spinlock_release_irqrestore(&listener->lock, flags);
    }
}

[[nodiscard]] int64_t unix_accept(SocketState *state, struct sockaddr *addr, socklen_t *len, int flags, bool nonblock)
{
    if (state->type != SOCK_STREAM || !state->listening)
        return -EINVAL;
    UnixSocket *listener = state->unix;
    const uint64_t deadline = deadline_after(state->rcv_timeout_ms);
    for (;;) {
        const uint64_t lock_flags = spinlock_acquire_irqsave(&listener->lock);
        if (listener->closed || !listener->listening) {
            spinlock_release_irqrestore(&listener->lock, lock_flags);
            return -EINVAL;
        }
        if (listener->pending_head) {
            UnixSocket *child = listener->pending_head;
            listener->pending_head = child->pending_next;
            if (!listener->pending_head)
                listener->pending_tail = nullptr;
            listener->pending_count--;
            child->pending_next = nullptr;
            scheduler_note_poll_event();
            scheduler_wake_all(&listener->pending_space);
            spinlock_release_irqrestore(&listener->lock, lock_flags);

            address_fill(child->peer, addr, len);
            SocketState *accepted = nullptr;
            const int64_t fd =
                socket_install(AF_UNIX, SOCK_STREAM, -1, child, (flags & SOCK_NONBLOCK) != 0 ? O_NONBLOCK : 0u,
                               (flags & SOCK_CLOEXEC) != 0, &accepted);
            if (fd >= 0)
                accepted->connected = true;
            return fd;
        }
        if (nonblock) {
            spinlock_release_irqrestore(&listener->lock, lock_flags);
            return -EAGAIN;
        }
        if (scheduler_signal_pending(process_get_current())) {
            spinlock_release_irqrestore(&listener->lock, lock_flags);
            return -EINTR;
        }
        if (deadline != 0 && static_cast<int64_t>(timer_get_ticks() - deadline) >= 0) {
            spinlock_release_irqrestore(&listener->lock, lock_flags);
            return -EAGAIN;
        }
        const bool timed = deadline != 0;
        Process *current = process_get_current();
        if (timed && !scheduler_note_wake_deadline(current, deadline)) {
            spinlock_release_irqrestore(&listener->lock, lock_flags);
            return -ENOMEM;
        }
        scheduler_wait(&listener->pending_data, &listener->lock);
        if (timed)
            scheduler_clear_wake_deadline(current);
        spinlock_release_irqrestore(&listener->lock, lock_flags);
    }
}

[[nodiscard]] int64_t unix_sendmsg(SocketState *state, const void *buf, size_t len, int flags,
                                   const struct sockaddr *dest, socklen_t dest_len, const void *control,
                                   size_t control_len)
{
    if ((flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL | MSG_DONTROUTE)) != 0)
        return -EOPNOTSUPP;
    if (len > 65535)
        return -EMSGSIZE;
    File *rights[k_max_rights];
    size_t rights_count = 0;
    const int64_t parsed_rights = rights_parse(control, control_len, rights, &rights_count);
    if (parsed_rights < 0)
        return parsed_rights;
    if (state->shut_write) {
        rights_release(rights, rights_count);
        return broken_pipe((flags & MSG_NOSIGNAL) != 0);
    }
    const bool nonblock = (flags & MSG_DONTWAIT) != 0;
    UnixSocket *socket = state->unix;

    if (state->type == SOCK_STREAM) {
        if (!socket->connected || !socket->out) {
            rights_release(rights, rights_count);
            return -ENOTCONN;
        }
        if (dest) {
            rights_release(rights, rights_count);
            return -EISCONN;
        }
        if (len == 0 && rights_count == 0)
            return 0;
        UnixAddress source = socket->local;
        const int64_t sent = queue_send(socket->out, buf, len, source, rights, rights_count, false, nonblock,
                                        (flags & MSG_NOSIGNAL) != 0);
        if (sent < 0)
            rights_release(rights, rights_count);
        return sent;
    }

    if (state->type != SOCK_DGRAM) {
        rights_release(rights, rights_count);
        return -EOPNOTSUPP;
    }
    if (socket->local.kind == AddressKind::Unnamed) {
        const int64_t bound = abstract_autobind(socket);
        if (bound < 0) {
            rights_release(rights, rights_count);
            return bound;
        }
    }

    UnixQueue *destination = nullptr;
    if (dest) {
        UnixAddress address;
        const int64_t parsed = address_parse(dest, dest_len, &address);
        if (parsed < 0) {
            rights_release(rights, rights_count);
            return parsed;
        }
        UnixSocket *target = nullptr;
        const int64_t resolved = address_resolve(address, &target);
        if (resolved < 0) {
            rights_release(rights, rights_count);
            return resolved;
        }
        const int64_t found = destination_queue(target, SOCK_DGRAM, &destination);
        socket_unref(target);
        if (found < 0) {
            rights_release(rights, rights_count);
            return found;
        }
    } else {
        const uint64_t lock_flags = spinlock_acquire_irqsave(&socket->lock);
        if (socket->dgram_connected && socket->dgram_default) {
            destination = socket->dgram_default;
            queue_ref(destination);
        }
        spinlock_release_irqrestore(&socket->lock, lock_flags);
        if (!destination) {
            rights_release(rights, rights_count);
            return -EDESTADDRREQ;
        }
    }
    const int64_t sent = queue_send(destination, buf, len, socket->local, rights, rights_count, true, nonblock, true);
    queue_unref(destination);
    if (sent < 0)
        rights_release(rights, rights_count);
    return sent;
}

[[nodiscard]] int64_t unix_recvmsg(SocketState *state, void *buf, size_t len, int flags, struct sockaddr *source,
                                   socklen_t *source_len, void *control, size_t *control_len, int *message_flags)
{
    if ((flags & ~(MSG_DONTWAIT | MSG_PEEK | MSG_TRUNC | MSG_CMSG_CLOEXEC)) != 0)
        return -EOPNOTSUPP;
    if (message_flags)
        *message_flags = 0;
    if (state->shut_read)
        return 0;
    UnixSocket *socket = state->unix;
    if (state->type == SOCK_STREAM && (!socket->connected || !socket->in))
        return -ENOTCONN;
    if (state->type != SOCK_STREAM && state->type != SOCK_DGRAM)
        return -EOPNOTSUPP;
    UnixQueue *queue = socket->in;
    if (!queue)
        return -ENOTCONN;
    const bool nonblock = (flags & MSG_DONTWAIT) != 0;
    const uint64_t deadline = deadline_after(state->rcv_timeout_ms);

    for (;;) {
        const uint64_t lock_flags = spinlock_acquire_irqsave(&queue->lock);
        if (queue->head) {
            const bool rights_first = control_len && queue->head->rights_count != 0;
            spinlock_release_irqrestore(&queue->lock, lock_flags);
            if (state->type == SOCK_DGRAM || rights_first || (flags & MSG_PEEK) != 0) {
                uint64_t returned = 0;
                const int64_t received = receive_one(queue, buf, len, flags, state->type == SOCK_DGRAM, source,
                                                     source_len, control, control_len, message_flags, &returned);
                if (received == -EAGAIN)
                    continue;
                return received < 0 ? received : static_cast<int64_t>(returned);
            }

            size_t total = 0;
            while (total < len) {
                const uint64_t read_flags = spinlock_acquire_irqsave(&queue->lock);
                UnixMessage *head = queue->head;
                if (!head || (control_len && head->rights_count != 0)) {
                    spinlock_release_irqrestore(&queue->lock, read_flags);
                    break;
                }
                const size_t remaining = head->size - head->offset;
                const size_t chunk = len - total < remaining ? len - total : remaining;
                if (chunk != 0)
                    kstring::memcpy(static_cast<uint8_t *>(buf) + total, head->data + head->offset, chunk);
                head->offset += chunk;
                queue->bytes -= chunk;
                total += chunk;
                queue_notify(&queue->space_wait);
                if (head->offset == head->size) {
                    UnixMessage *done = queue_detach_locked(queue);
                    spinlock_release_irqrestore(&queue->lock, read_flags);
                    message_free(done);
                } else {
                    spinlock_release_irqrestore(&queue->lock, read_flags);
                }
            }
            if (total != 0 || len == 0) {
                if (control_len)
                    *control_len = 0;
                return static_cast<int64_t>(total);
            }
            continue;
        }
        if (!queue->reader_open || (state->type == SOCK_STREAM && !queue->writer_open)) {
            spinlock_release_irqrestore(&queue->lock, lock_flags);
            return 0;
        }
        const int64_t waited = queue_wait(queue, &queue->data_wait, nonblock, deadline);
        if (waited != 0) {
            spinlock_release_irqrestore(&queue->lock, lock_flags);
            return waited;
        }
        spinlock_release_irqrestore(&queue->lock, lock_flags);
    }
}

int unix_poll(SocketState *state, uint32_t events, uint32_t *revents)
{
    UnixSocket *socket = state->unix;
    uint32_t ready = 0;
    if (state->listening) {
        const uint64_t flags = spinlock_acquire_irqsave(&socket->lock);
        if (socket->pending_head)
            ready |= EPOLLIN;
        if (socket->closed)
            ready |= EPOLLHUP;
        spinlock_release_irqrestore(&socket->lock, flags);
    } else if (socket->in) {
        UnixQueue *in = socket->in;
        const uint64_t flags = spinlock_acquire_irqsave(&in->lock);
        if (state->shut_read || in->head || !in->reader_open || (state->type == SOCK_STREAM && !in->writer_open))
            ready |= EPOLLIN;
        if (!in->reader_open || (state->type == SOCK_STREAM && !in->writer_open))
            ready |= EPOLLHUP;
        spinlock_release_irqrestore(&in->lock, flags);
        if (state->type == SOCK_DGRAM) {
            if (!state->shut_write)
                ready |= EPOLLOUT;
        } else if (socket->out) {
            UnixQueue *out = socket->out;
            const uint64_t out_flags = spinlock_acquire_irqsave(&out->lock);
            if (!state->shut_write && out->reader_open && out->messages < k_queue_messages &&
                out->bytes < k_queue_bytes)
                ready |= EPOLLOUT;
            if (!out->reader_open)
                ready |= EPOLLERR | EPOLLHUP;
            spinlock_release_irqrestore(&out->lock, out_flags);
        }
    }
    *revents = ready & events;
    return 0;
}

[[nodiscard]] int64_t unix_shutdown(SocketState *state, int how)
{
    UnixSocket *socket = state->unix;
    if (state->type == SOCK_STREAM && !socket->connected)
        return -ENOTCONN;
    if (how != SHUT_RD)
        queue_close_writer(socket->out);
    if (how != SHUT_WR)
        queue_close_reader(socket->in);
    return 0;
}

void unix_getsockname(SocketState *state, struct sockaddr *addr, socklen_t *len)
{
    UnixSocket *socket = state->unix;
    const uint64_t flags = spinlock_acquire_irqsave(&socket->lock);
    const UnixAddress local = socket->local;
    spinlock_release_irqrestore(&socket->lock, flags);
    address_fill(local, addr, len);
}

[[nodiscard]] int64_t unix_getpeername(SocketState *state, struct sockaddr *addr, socklen_t *len)
{
    UnixSocket *socket = state->unix;
    const uint64_t flags = spinlock_acquire_irqsave(&socket->lock);
    const bool connected = state->type == SOCK_STREAM ? socket->connected : socket->dgram_connected;
    const UnixAddress peer = socket->peer;
    spinlock_release_irqrestore(&socket->lock, flags);
    if (!connected)
        return -ENOTCONN;
    address_fill(peer, addr, len);
    return 0;
}
