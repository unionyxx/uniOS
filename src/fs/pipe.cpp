#include <kernel/debug.h>
#include <kernel/fs/pipe.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/sync/spinlock.h>
#include <libk/kstring.h>
#include <uapi/errno.h>

// Anonymous pipes: a ring buffer per pipe with a read and a write wait
// queue. Reads block until data or EOF, writes until every byte fits; both
// honor O_NONBLOCK and report EINTR when a signal interrupts them.

// Writes of at most PIPE_BUF bytes are never split: with several writers,
// such a write is copied under one lock hold and never interleaves.
#define PIPE_BUF 4096

struct PipeInternal : public Pipe
{
    Spinlock lock;
    uint8_t *buffer; // PIPE_BUFFER_SIZE bytes, owned by the pipe
    // Bumped by pipe_create() when this slot is recycled: a reader/writer
    // blocked (or mid-check) when another core closed both ends and the slot
    // was reused must detect the recycling instead of operating on the new
    // pipe's data and queues.
    uint64_t gen;
};

static PipeInternal pipes[MAX_PIPES];
static bool pipes_initialized = false;
static Spinlock g_pipe_slot_lock = SPINLOCK_INIT;

static int pipe_id_of(const VNode *node)
{
    return static_cast<int>(reinterpret_cast<uintptr_t>(node->fs_data) >> 1);
}

static bool pipe_is_write_end(const VNode *node)
{
    return (reinterpret_cast<uintptr_t>(node->fs_data) & 1) != 0;
}

static PipeInternal *pipe_lookup(int pipe_id)
{
    if (pipe_id < 0 || pipe_id >= MAX_PIPES)
        return nullptr;
    PipeInternal *p = &pipes[pipe_id];
    if (!p->in_use)
        return nullptr;
    return p;
}

void pipe_init()
{
    if (pipes_initialized)
        return;
    for (int i = 0; i < MAX_PIPES; i++) {
        pipes[i].in_use = false;
        pipes[i].lock = SPINLOCK_INIT;
    }
    pipes_initialized = true;
}

int pipe_create()
{
    pipe_init();

    // The slot scan is serialized: two cores racing an unlocked scan could
    // claim the same slot and cross-wire their wait queues.
    uint64_t flags = spinlock_acquire_irqsave(&g_pipe_slot_lock);
    for (int i = 0; i < MAX_PIPES; i++) {
        if (!pipes[i].in_use) {
            PipeInternal *p = &pipes[i];
            if (!p->buffer) {
                p->buffer = static_cast<uint8_t *>(malloc(PIPE_BUFFER_SIZE));
                if (!p->buffer) {
                    spinlock_release_irqrestore(&g_pipe_slot_lock, flags);
                    return -ENOMEM;
                }
            }
            p->in_use = true;
            p->read_pos = 0;
            p->write_pos = 0;
            p->count = 0;
            p->write_closed = false;
            p->read_closed = false;
            p->data_wait = {nullptr, nullptr};
            p->space_wait = {nullptr, nullptr};
            p->gen++;
            spinlock_release_irqrestore(&g_pipe_slot_lock, flags);
            return i;
        }
    }
    spinlock_release_irqrestore(&g_pipe_slot_lock, flags);
    return -ENFILE;
}

static int64_t pipe_vfs_read(VNode *node, void *buf, uint64_t count, uint64_t, File *file)
{
    PipeInternal *p = pipe_lookup(pipe_id_of(node));
    if (!p)
        return -EBADF;

    const bool nonblock = (file->flags & O_NONBLOCK) != 0;
    auto *out = static_cast<uint8_t *>(buf);
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    const uint64_t my_gen = p->gen;
    while (true) {
        if (p->count > 0) {
            const uint64_t to_read = count < p->count ? count : p->count;
            for (uint64_t i = 0; i < to_read; i++) {
                out[i] = p->buffer[p->read_pos];
                p->read_pos = (p->read_pos + 1) % PIPE_BUFFER_SIZE;
            }
            p->count -= to_read;
            scheduler_note_poll_event();
            scheduler_wake_all(&p->space_wait);
            spinlock_release_irqrestore(&p->lock, flags);
            return static_cast<int64_t>(to_read);
        }

        if (p->write_closed) {
            spinlock_release_irqrestore(&p->lock, flags);
            return 0; // EOF: no writer is left
        }

        if (nonblock) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -EAGAIN;
        }
        if (scheduler_signal_pending(process_get_current())) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -EINTR; // deliver pending signals (fatal or handled)
        }

        scheduler_wait(&p->data_wait, &p->lock);
        // The slot may have been closed and recycled while we slept: without
        // the generation check this loop would go on reading the NEW pipe's
        // data (cross-process data theft) or block on its queues.
        if (!p->in_use || p->gen != my_gen) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -EBADF;
        }
    }
}

static int64_t pipe_vfs_write(VNode *node, const void *buf, uint64_t count, uint64_t, File *file)
{
    PipeInternal *p = pipe_lookup(pipe_id_of(node));
    if (!p)
        return -EBADF;

    const bool nonblock = (file->flags & O_NONBLOCK) != 0;
    const auto *in = static_cast<const uint8_t *>(buf);
    uint64_t done = 0;
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    const uint64_t my_gen = p->gen;
    while (true) {
        if (p->read_closed) {
            spinlock_release_irqrestore(&p->lock, flags);
            if (done > 0)
                return static_cast<int64_t>(done);
            signal_send_current(SIGPIPE);
            return -EPIPE; // broken pipe
        }
        if (done == count) {
            spinlock_release_irqrestore(&p->lock, flags);
            return static_cast<int64_t>(done); // every byte is in the pipe
        }

        const uint64_t remaining = count - done;
        const uint64_t space = PIPE_BUFFER_SIZE - p->count;
        // A small write waits for room for all of it instead of splitting.
        if (space > 0 && (remaining > PIPE_BUF || space >= remaining)) {
            const uint64_t to_write = remaining < space ? remaining : space;
            for (uint64_t i = 0; i < to_write; i++) {
                p->buffer[p->write_pos] = in[done + i];
                p->write_pos = (p->write_pos + 1) % PIPE_BUFFER_SIZE;
            }
            p->count += to_write;
            done += to_write;
            scheduler_note_poll_event();
            scheduler_wake_all(&p->data_wait);
            continue;
        }

        // The pipe is full.
        if (nonblock) {
            spinlock_release_irqrestore(&p->lock, flags);
            return done > 0 ? static_cast<int64_t>(done) : -EAGAIN;
        }
        if (scheduler_signal_pending(process_get_current())) {
            spinlock_release_irqrestore(&p->lock, flags);
            return done > 0 ? static_cast<int64_t>(done) : -EINTR;
        }

        scheduler_wait(&p->space_wait, &p->lock);
        if (!p->in_use || p->gen != my_gen) {
            // Slot recycled while we slept: this pipe no longer exists.
            spinlock_release_irqrestore(&p->lock, flags);
            return done > 0 ? static_cast<int64_t>(done) : -EPIPE;
        }
    }
}

static int pipe_poll(VNode *node, File *, uint32_t events, uint32_t *revents)
{
    PipeInternal *p = pipe_lookup(pipe_id_of(node));
    if (!p) {
        *revents = EPOLLERR | EPOLLHUP;
        return 0;
    }

    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    uint32_t ready = 0;
    if (!pipe_is_write_end(node)) {
        if (p->count > 0)
            ready |= EPOLLIN;
        if (p->write_closed)
            ready |= EPOLLIN | EPOLLHUP;
    } else {
        if (p->count < PIPE_BUFFER_SIZE && !p->read_closed)
            ready |= EPOLLOUT;
        if (p->read_closed)
            ready |= EPOLLERR | EPOLLHUP;
    }
    spinlock_release_irqrestore(&p->lock, flags);

    *revents = ready & events;
    return 0;
}

static void pipe_vfs_close(VNode *node)
{
    PipeInternal *p = pipe_lookup(pipe_id_of(node));
    if (!p)
        return;

    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    if (pipe_is_write_end(node)) {
        p->write_closed = true;
        scheduler_note_poll_event();
        scheduler_wake_all(&p->data_wait);
    } else {
        p->read_closed = true;
        scheduler_note_poll_event();
        scheduler_wake_all(&p->space_wait);
        // A reader blocked on an empty pipe must also be woken: with the read
        // end gone it observes EOF instead of hanging forever.
        scheduler_wake_all(&p->data_wait);
    }
    // Both ends closed: the slot can be handed out again. The buffer stays
    // allocated for the next pipe that claims the slot.
    if (p->write_closed && p->read_closed)
        p->in_use = false;
    spinlock_release_irqrestore(&p->lock, flags);
}

static VNodeOps pipe_ops = {.read = pipe_vfs_read,
                            .write = pipe_vfs_write,
                            .getdent = nullptr,
                            .poll = pipe_poll,
                            .ioctl = nullptr,
                            .lookup = nullptr,
                            .create = nullptr,
                            .mkdir = nullptr,
                            .unlink = nullptr,
                            .rename = nullptr,
                            .truncate = nullptr,
                            .sync = nullptr,
                            .close = pipe_vfs_close};

VNode *pipe_get_vnode(int pipe_id, bool is_write)
{
    VNode *node = vfs_create_vnode(vfs_next_device_id(), 0, false, &pipe_ops,
                                   reinterpret_cast<void *>(static_cast<uintptr_t>(pipe_id * 2 + (is_write ? 1 : 0))));
    if (node)
        node->mode = S_IFIFO | 0600;
    return node;
}

int pipe_create_fds(int fds[2], bool cloexec)
{
    fds[0] = -1;
    fds[1] = -1;

    const int pipe_id = pipe_create();
    if (pipe_id < 0)
        return pipe_id;

    // One open file per end. Each is released (closing that end) unless both
    // descriptors install.
    VNode *read_node = pipe_get_vnode(pipe_id, false);
    VNode *write_node = read_node ? pipe_get_vnode(pipe_id, true) : nullptr;
    File *read_file = read_node ? file_create(read_node, O_RDONLY) : nullptr;
    File *write_file = write_node ? file_create(write_node, O_WRONLY) : nullptr;
    if (!read_file || !write_file) {
        if (read_file)
            file_release(read_file);
        else if (read_node)
            vfs_close_vnode(read_node);
        if (write_file)
            file_release(write_file);
        else if (write_node)
            vfs_close_vnode(write_node);
        return -ENOMEM;
    }

    int installed[2] = {-1, -1};
    installed[0] = fd_install(read_file, 0, cloexec);
    if (installed[0] >= 0)
        installed[1] = fd_install(write_file, installed[0] + 1, cloexec);
    file_release(read_file);
    file_release(write_file);

    if (installed[1] < 0) {
        const int err = installed[0] < 0 ? installed[0] : installed[1];
        if (installed[0] >= 0)
            fd_close(installed[0]);
        return err;
    }

    fds[0] = installed[0];
    fds[1] = installed[1];
    return 0;
}
