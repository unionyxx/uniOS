#include <kernel/debug.h>
#include <kernel/event.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/sync/epoll.h>
#include <kernel/sync/spinlock.h>
#include <kernel/time/timer.h>
#include <kernel/user_ptr.h>
#include <libk/kstring.h>
#include <uapi/errno.h>
#include <uapi/poll.h>

#define STAC()                                                                                                         \
    do {                                                                                                               \
        if (g_cpu_features.has_smap)                                                                                   \
            asm volatile("stac" ::: "memory");                                                                         \
    } while (0)

#define CLAC()                                                                                                         \
    do {                                                                                                               \
        if (g_cpu_features.has_smap)                                                                                   \
            asm volatile("clac" ::: "memory");                                                                         \
    } while (0)

// One epoll instance per fd. Interest is keyed by descriptor number and
// always level-triggered: each wait reports the fds that are ready now.

struct EpollItem
{
    int fd;
    uint32_t events;
    epoll_data_t data;
    EpollItem *next;
};

struct EpollInstance
{
    Spinlock lock;
    EpollItem *items;
};

static void epoll_vnode_close(VNode *node)
{
    if (!node || !node->fs_data)
        return;

    auto *inst = static_cast<EpollInstance *>(node->fs_data);
    uint64_t flags = spinlock_acquire_irqsave(&inst->lock);

    EpollItem *curr = inst->items;
    while (curr) {
        EpollItem *next = curr->next;
        free(curr);
        curr = next;
    }

    spinlock_release_irqrestore(&inst->lock, flags);
    free(inst);
    node->fs_data = nullptr;
}

static VNodeOps epoll_ops = {.read = nullptr,
                             .write = nullptr,
                             .getdent = nullptr,
                             .poll = nullptr,
                             .ioctl = nullptr,
                             .lookup = nullptr,
                             .create = nullptr,
                             .mkdir = nullptr,
                             .unlink = nullptr,
                             .rename = nullptr,
                             .truncate = nullptr,
                             .sync = nullptr,
                             .close = epoll_vnode_close};

int64_t sys_epoll_create(int size)
{
    if (size <= 0)
        return -EINVAL; // EINVAL

    auto *inst = static_cast<EpollInstance *>(malloc(sizeof(EpollInstance)));
    if (!inst)
        return -ENOMEM;

    spinlock_init(&inst->lock);
    inst->items = nullptr;

    VNode *node = vfs_create_vnode(vfs_next_device_id(), 0, false, &epoll_ops, inst);
    if (!node) {
        free(inst);
        return -ENOMEM;
    }

    File *file = file_create(node, O_RDWR); // takes over the node reference
    if (!file) {
        vfs_close_vnode(node);
        return -ENOMEM;
    }
    const int fd = fd_install(file, 0, false);
    file_release(file);
    return fd;
}

// Returns a referenced file for `fd` when it is an epoll instance.
[[nodiscard]] static File *epoll_instance_file(int epfd)
{
    File *file = fd_get(epfd);
    if (file && (!file->vnode || file->vnode->ops != &epoll_ops)) {
        file_release(file);
        return nullptr;
    }
    return file;
}

int64_t sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
    File *ep_file = epoll_instance_file(epfd);
    if (!ep_file)
        return -EBADF;
    auto *inst = static_cast<EpollInstance *>(ep_file->vnode->fs_data);

    File *target = fd_get(fd);
    if (!target) {
        file_release(ep_file);
        return -EBADF;
    }
    const bool target_is_epoll = target->vnode && target->vnode->ops == &epoll_ops;
    file_release(target);

    if (target_is_epoll) {
        // Nesting epoll instances is not supported: the inner instance has
        // no readiness of its own to report.
        file_release(ep_file);
        return -ELOOP;
    }

    struct epoll_event local_event = {0, {0}};
    if (op == EPOLL_CTL_ADD || op == EPOLL_CTL_MOD) {
        // The event pointer is dereferenced below through STAC: without this
        // validation a kernel or unmapped address would be an arbitrary
        // kernel read (and an unfaultable kernel-mode #PF on unmapped).
        if (!event || !validate_user_ptr(event, sizeof(struct epoll_event), false)) {
            file_release(ep_file);
            return -EFAULT;
        }
        STAC();
        local_event = *event;
        CLAC();
    }

    uint64_t inst_flags = spinlock_acquire_irqsave(&inst->lock);
    int64_t result = -EINVAL;

    if (op == EPOLL_CTL_ADD) {
        result = -EEXIST;
        for (EpollItem *curr = inst->items; curr; curr = curr->next) {
            if (curr->fd == fd) {
                spinlock_release_irqrestore(&inst->lock, inst_flags);
                file_release(ep_file);
                return result;
            }
        }

        auto *item = static_cast<EpollItem *>(malloc(sizeof(EpollItem)));
        if (!item) {
            spinlock_release_irqrestore(&inst->lock, inst_flags);
            file_release(ep_file);
            return -ENOMEM;
        }
        item->fd = fd;
        item->events = local_event.events;
        item->data = local_event.data;
        item->next = inst->items;
        inst->items = item;
        result = 0;
    } else if (op == EPOLL_CTL_MOD) {
        result = -ENOENT;
        for (EpollItem *curr = inst->items; curr; curr = curr->next) {
            if (curr->fd == fd) {
                curr->events = local_event.events;
                curr->data = local_event.data;
                result = 0;
                break;
            }
        }
    } else if (op == EPOLL_CTL_DEL) {
        result = -ENOENT;
        EpollItem **link = &inst->items;
        while (*link) {
            if ((*link)->fd == fd) {
                EpollItem *target_item = *link;
                *link = target_item->next;
                free(target_item);
                result = 0;
                break;
            }
            link = &(*link)->next;
        }
    }

    spinlock_release_irqrestore(&inst->lock, inst_flags);
    file_release(ep_file);
    return result;
}

// State captured before the park; the recheck below compares it.
struct EpollRecheckCtx
{
    Process *proc;
    uint64_t poll_gen;
};

static bool epoll_recheck(void *raw)
{
    auto *ctx = static_cast<EpollRecheckCtx *>(raw);
    if (scheduler_signal_pending(ctx->proc))
        return true;
    if (!event_empty(ctx->proc->event_queue))
        return true;
    return scheduler_poll_generation() != ctx->poll_gen;
}

// The leaf lock of every poll wait (poll and epoll share one queue).
static Spinlock g_poll_wait_lock = SPINLOCK_INIT;

// Parks the caller until something pollable changes (the poll generation
// moves), an event arrives, a signal is pending, or `deadline_ticks` passes
// (0: no deadline). `poll_gen` is the generation the caller observed before
// deciding to wait; the recheck compares against it, so a change between
// the caller's scan and the park is never slept over. Returns 0 to look
// again (also after the deadline), -EINTR, or -ENOMEM when the deadline
// could not be registered.
[[nodiscard]] static int64_t poll_park(Process *current, uint64_t poll_gen, uint64_t deadline_ticks)
{
    if (!event_empty(current->event_queue))
        return 0;
    if (scheduler_signal_pending(current))
        return -EINTR;
    // The wait queue has no native timeout: register this waiter's deadline
    // in the timed-wait registry so the tick walker wakes us when it
    // expires. The entry is kept until we actually park (the walker
    // re-checks), so arming before the queue push cannot lose the timeout.
    // A refused registration must fail the wait: parking without a deadline
    // would sleep past the timeout on a quiet system with nothing to wake us.
    if (deadline_ticks != 0 && !scheduler_note_epoll_deadline(current, deadline_ticks))
        return -ENOMEM;

    // Queued sleep with a lost-wakeup guard: if a pollable object changed
    // state (or an event arrived) between the caller's scan and the queue
    // push, the recheck sees it and we never sleep.
    EpollRecheckCtx recheck_ctx = {current, poll_gen};
    const uint64_t wait_flags = spinlock_acquire_irqsave(&g_poll_wait_lock);
    scheduler_wait_rechecked(&g_epoll_wait_queue, &g_poll_wait_lock, epoll_recheck, &recheck_ctx);
    // scheduler_wait re-acquires the leaf lock before returning, so it must
    // be released the same way (interrupts still off), and the caller's
    // interrupt state restored afterwards.
    spinlock_release(&g_poll_wait_lock);
    interrupts_restore(wait_flags);
    // The wait ended (event, poll wake, signal or the deadline walker): drop
    // this registration before the next one can be armed. A lingering entry
    // makes the next arm fail and could mark a later, unrelated blocked
    // wait of this process as a timeout.
    scheduler_clear_wake_deadline(current);
    return 0;
}

[[nodiscard]] static uint64_t poll_deadline(int timeout_ms)
{
    if (timeout_ms <= 0)
        return 0;
    const uint64_t ticks = (static_cast<uint64_t>(timeout_ms) * timer_get_frequency()) / 1000;
    return timer_get_ticks() + (ticks == 0 ? 1 : ticks);
}

// poll(2) on kernel memory: fills revents and answers how many descriptors
// have any, 0 when the timeout passed first, or -errno.
[[nodiscard]] int64_t poll_fds(struct pollfd *fds, nfds_t nfds, int timeout)
{
    Process *current = process_get_current();
    if (!current)
        return -EBADF;

    const uint64_t deadline = poll_deadline(timeout);
    while (true) {
        // The generation is read before the scan: a change after this point
        // moves it, and the park's recheck then returns at once.
        const uint64_t poll_gen = scheduler_poll_generation();
        int ready = 0;
        for (nfds_t i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0)
                continue; // negative fds are skipped
            File *file = fd_get(fds[i].fd);
            if (!file || !file->vnode) {
                fds[i].revents = POLLNVAL;
                ready++;
                if (file)
                    file_release(file);
                continue;
            }
            // The normal read/write bands are the in/out events here.
            uint32_t wanted = 0;
            if (fds[i].events & (POLLIN | POLLRDNORM))
                wanted |= EPOLLIN;
            if (fds[i].events & (POLLOUT | POLLWRNORM))
                wanted |= EPOLLOUT;
            // The file layer speaks epoll bits; poll's differ for OUT, ERR and HUP.
            uint32_t epoll_revents = 0;
            vfs_file_poll(file, wanted, &epoll_revents);
            file_release(file);
            uint32_t occurred = 0;
            if (epoll_revents & EPOLLIN)
                occurred |= POLLIN | POLLRDNORM;
            if (epoll_revents & EPOLLOUT)
                occurred |= POLLOUT | POLLWRNORM;
            if (epoll_revents & EPOLLERR)
                occurred |= POLLERR;
            if (epoll_revents & EPOLLHUP)
                occurred |= POLLHUP;
            fds[i].revents = static_cast<short>(occurred);
            if (occurred != 0)
                ready++;
        }

        if (ready != 0 || timeout == 0)
            return ready;
        const int64_t parked = poll_park(current, poll_gen, deadline);
        if (parked != 0)
            return parked;
        // A queued event ends the wait with nothing to report, as epoll
        // does, so the caller can go and process it.
        if (!event_empty(current->event_queue))
            return 0;
        if (deadline != 0 && static_cast<int64_t>(timer_get_ticks() - deadline) >= 0)
            return 0;
    }
}

int64_t sys_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout)
{
    if (maxevents <= 0)
        return -EINVAL;
    // The events array is written below through STAC: without this validation
    // a kernel or unmapped address would be an arbitrary kernel write.
    if (!events || !validate_user_ptr(events, static_cast<size_t>(maxevents) * sizeof(struct epoll_event), true))
        return -EFAULT;

    Process *current = process_get_current();
    if (!current)
        return -EBADF;

    File *ep_file = epoll_instance_file(epfd);
    if (!ep_file)
        return -EBADF;
    auto *inst = static_cast<EpollInstance *>(ep_file->vnode->fs_data);

    const uint64_t deadline = poll_deadline(timeout);
    int num_ready = 0;

    while (true) {
        uint64_t inst_flags = spinlock_acquire_irqsave(&inst->lock);
        const uint64_t poll_gen = scheduler_poll_generation();
        EpollItem *curr = inst->items;
        while (curr && num_ready < maxevents) {
            File *target = fd_get(curr->fd);
            uint32_t occurred = 0;
            if (target) {
                // A closed descriptor stays registered but is never ready;
                // the next wait skips it.
                vfs_file_poll(target, curr->events, &occurred);
                file_release(target);
            }
            if (occurred != 0) {
                STAC();
                events[num_ready].events = occurred;
                events[num_ready].data = curr->data;
                CLAC();
                num_ready++;
            }
            curr = curr->next;
        }
        spinlock_release_irqrestore(&inst->lock, inst_flags);

        if (num_ready > 0 || timeout == 0)
            break;
        // A pending signal breaks the block: it is delivered on the return
        // to user mode.
        const int64_t parked = poll_park(current, poll_gen, deadline);
        if (parked == -EINTR) {
            num_ready = -EINTR;
            break;
        }
        if (parked != 0) {
            num_ready = parked;
            break;
        }
        if (!event_empty(current->event_queue))
            break;
        if (deadline != 0 && static_cast<int64_t>(timer_get_ticks() - deadline) >= 0)
            break;
    }

    file_release(ep_file);
    return num_ready;
}

int64_t sys_poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    if (nfds > 1024)
        return -EINVAL;
    const size_t bytes = static_cast<size_t>(nfds) * sizeof(struct pollfd);
    if (nfds != 0 && !validate_user_ptr(fds, bytes, true))
        return -EFAULT;

    // The array is bounced, and only the revents come back: a descriptor the
    // caller closes meanwhile cannot make the kernel write anywhere new.
    auto *copy = static_cast<struct pollfd *>(malloc(bytes ? bytes : 1));
    if (!copy)
        return -ENOMEM;
    if (nfds != 0) {
        KSTAC();
        const bool ok = safe_copy_from_user(copy, fds, bytes);
        KCLAC();
        if (!ok) {
            free(copy);
            return -EFAULT;
        }
    }
    const int64_t ready = poll_fds(copy, nfds, timeout);
    if (ready != -ENOMEM && nfds != 0) {
        KSTAC();
        for (nfds_t i = 0; i < nfds; i++) {
            const bool ok = safe_copy_to_user(&fds[i].revents, &copy[i].revents, sizeof(fds[i].revents));
            if (!ok)
                break;
        }
        KCLAC();
    }
    free(copy);
    return ready;
}
