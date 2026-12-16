#include <kernel/fs/pty.h>
#include <kernel/fs/vfs.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/time/timer.h>
#include <kernel/user_ptr.h>
#include <libk/kstring.h>
#include <uapi/errno.h>
#include <uapi/ioctl.h>
#include <uapi/termios.h>

namespace {

constexpr uint32_t kMaxPtys = 16;
constexpr uint32_t kQueueCapacity = 16384;
constexpr uint32_t kLineCapacity = 4096;

struct PtyQueue
{
    uint8_t bytes[kQueueCapacity];
    uint32_t read_pos;
    uint32_t write_pos;
    uint32_t count;
    WaitQueue data_wait;
    WaitQueue space_wait;
};

struct Pty
{
    Spinlock lock;
    PtyQueue to_slave;
    PtyQueue to_master;
    uint8_t line[kLineCapacity];
    uint32_t line_len;
    termios tio;
    winsize win;
    uint64_t session;
    uint64_t foreground;
    uint32_t slave_refs;
    bool in_use;
    bool master_closed;
    bool slave_ever_open;
    bool locked;
    bool stopped;
    bool eof_pending;
};

Pty g_ptys[kMaxPtys];
Spinlock g_pty_slot_lock = SPINLOCK_INIT;
VNodeOps g_master_ops;
VNodeOps g_slave_ops;

uint32_t queue_push(PtyQueue *q, const uint8_t *in, uint32_t count)
{
    const uint32_t space = kQueueCapacity - q->count;
    const uint32_t n = count < space ? count : space;
    for (uint32_t i = 0; i < n; i++) {
        q->bytes[q->write_pos] = in[i];
        q->write_pos = (q->write_pos + 1) % kQueueCapacity;
    }
    q->count += n;
    if (n != 0) {
        scheduler_note_poll_event();
        scheduler_wake_all(&q->data_wait);
    }
    return n;
}

uint32_t queue_pop(PtyQueue *q, uint8_t *out, uint32_t count)
{
    const uint32_t n = count < q->count ? count : q->count;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = q->bytes[q->read_pos];
        q->read_pos = (q->read_pos + 1) % kQueueCapacity;
    }
    q->count -= n;
    if (n != 0) {
        scheduler_note_poll_event();
        scheduler_wake_all(&q->space_wait);
    }
    return n;
}

void wake_pair(Pty *p)
{
    scheduler_note_poll_event();
    scheduler_wake_all(&p->to_slave.data_wait);
    scheduler_wake_all(&p->to_slave.space_wait);
    scheduler_wake_all(&p->to_master.data_wait);
    scheduler_wake_all(&p->to_master.space_wait);
}

void default_termios(Pty *p)
{
    kstring::zero_memory(&p->tio, sizeof(p->tio));
    p->tio.c_iflag = ICRNL | IXON;
    p->tio.c_oflag = OPOST | ONLCR;
    p->tio.c_cflag = CS8 | CREAD | CLOCAL;
    p->tio.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN;
    p->tio.c_cc[VINTR] = 3;
    p->tio.c_cc[VQUIT] = 28;
    p->tio.c_cc[VERASE] = 127;
    p->tio.c_cc[VKILL] = 21;
    p->tio.c_cc[VEOF] = 4;
    p->tio.c_cc[VMIN] = 1;
    p->tio.c_cc[VSTART] = 17;
    p->tio.c_cc[VSTOP] = 19;
    p->tio.c_cc[VSUSP] = 26;
    p->tio.c_cc[VREPRINT] = 18;
    p->tio.c_cc[VWERASE] = 23;
    p->tio.c_cc[VLNEXT] = 22;
    p->tio.c_ispeed = B38400;
    p->tio.c_ospeed = B38400;
    p->win = {24, 80, 0, 0};
}

void echo_output(Pty *p, uint8_t c)
{
    // Losing an echo under extreme output pressure must never lose input.
    if (p->to_master.count == kQueueCapacity)
        return;
    if (c == '\n' && (p->tio.c_oflag & OPOST) && (p->tio.c_oflag & ONLCR)) {
        const uint8_t cr = '\r';
        (void)queue_push(&p->to_master, &cr, 1);
    }
    (void)queue_push(&p->to_master, &c, 1);
}

void echo_input(Pty *p, uint8_t c)
{
    if ((p->tio.c_lflag & ECHO) || (c == '\n' && (p->tio.c_lflag & ECHONL)))
        echo_output(p, c);
}

bool flush_line(Pty *p)
{
    if (p->line_len > kQueueCapacity - p->to_slave.count)
        return false;
    (void)queue_push(&p->to_slave, p->line, p->line_len);
    p->line_len = 0;
    return true;
}

void pty_signal(Pty *p, int sig)
{
    if (p->foreground != 0)
        (void)sys_kill(-static_cast<int64_t>(p->foreground), sig);
}

bool master_input_char(Pty *p, uint8_t c)
{
    if (p->tio.c_iflag & ISTRIP)
        c &= 0x7F;
    if (c == '\r') {
        if (p->tio.c_iflag & IGNCR)
            return true;
        if (p->tio.c_iflag & ICRNL)
            c = '\n';
    } else if (c == '\n' && (p->tio.c_iflag & INLCR)) {
        c = '\r';
    }

    if (p->tio.c_iflag & IXON) {
        if (c == p->tio.c_cc[VSTOP]) {
            p->stopped = true;
            wake_pair(p);
            return true;
        }
        if (c == p->tio.c_cc[VSTART]) {
            p->stopped = false;
            wake_pair(p);
            return true;
        }
    }
    if (p->tio.c_lflag & ISIG) {
        int sig = 0;
        if (c == p->tio.c_cc[VINTR])
            sig = SIGINT;
        else if (c == p->tio.c_cc[VQUIT])
            sig = SIGQUIT;
        else if (c == p->tio.c_cc[VSUSP])
            sig = SIGTSTP;
        if (sig != 0) {
            if (!(p->tio.c_lflag & NOFLSH)) {
                p->line_len = 0;
                p->eof_pending = false;
                p->to_slave.read_pos = p->to_slave.write_pos = p->to_slave.count = 0;
                p->to_master.read_pos = p->to_master.write_pos = p->to_master.count = 0;
                wake_pair(p);
            }
            pty_signal(p, sig);
            return true;
        }
    }

    if (!(p->tio.c_lflag & ICANON)) {
        if (queue_push(&p->to_slave, &c, 1) != 1)
            return false;
        echo_input(p, c);
        return true;
    }

    if (c == p->tio.c_cc[VERASE]) {
        if (p->line_len != 0) {
            p->line_len--;
            if (p->tio.c_lflag & ECHOE) {
                echo_output(p, '\b');
                echo_output(p, ' ');
                echo_output(p, '\b');
            }
        }
        return true;
    }
    if (c == p->tio.c_cc[VKILL]) {
        p->line_len = 0;
        if (p->tio.c_lflag & ECHOK) {
            echo_output(p, '^');
            echo_output(p, 'U');
            echo_output(p, '\n');
        }
        return true;
    }
    if (c == p->tio.c_cc[VEOF]) {
        if (p->line_len != 0)
            return flush_line(p);
        p->eof_pending = true;
        scheduler_note_poll_event();
        scheduler_wake_all(&p->to_slave.data_wait);
        return true;
    }

    const bool newline = c == '\n' || (p->tio.c_cc[VEOL] != 0 && c == p->tio.c_cc[VEOL]);
    if (newline) {
        // A full line is published before its delimiter can be appended. If
        // either flush lacks space, leave both the line and its echo untouched
        // so a nonblocking retry cannot duplicate the delimiter.
        if (p->line_len == kLineCapacity && !flush_line(p))
            return false;
        if (p->line_len + 1 > kQueueCapacity - p->to_slave.count)
            return false;
        p->line[p->line_len++] = c;
        echo_input(p, c);
        return flush_line(p);
    }
    if (p->line_len == kLineCapacity && !flush_line(p))
        return false;
    p->line[p->line_len++] = c;
    echo_input(p, c);
    return true;
}

int64_t master_read(VNode *, void *buf, uint64_t count, uint64_t, File *file)
{
    if (count == 0)
        return 0;
    if (count > UINT32_MAX)
        count = UINT32_MAX;
    Pty *p = static_cast<Pty *>(file->vnode->fs_data);
    auto *out = static_cast<uint8_t *>(buf);
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    for (;;) {
        if (p->to_master.count != 0) {
            const uint32_t n = queue_pop(&p->to_master, out, static_cast<uint32_t>(count));
            spinlock_release_irqrestore(&p->lock, flags);
            return n;
        }
        if (p->slave_ever_open && p->slave_refs == 0) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -EIO;
        }
        if (file->flags & O_NONBLOCK) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -EAGAIN;
        }
        if (scheduler_signal_pending(process_get_current())) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -EINTR;
        }
        scheduler_wait(&p->to_master.data_wait, &p->lock);
    }
}

bool pty_group_orphaned(const Process *current)
{
    if (!current)
        return false;
    bool orphaned = true;
    const uint64_t flags = scheduler_big_lock_irqsave();
    Process *member = scheduler_get_process_list();
    if (member) {
        do {
            if (member->state != ProcessState_Zombie && member->pgid == current->pgid && member->sid == current->sid) {
                Process *parent = process_find_by_pid_locked(member->parent_pid);
                if (parent && parent->state != ProcessState_Zombie && parent->sid == current->sid &&
                    parent->pgid != current->pgid) {
                    orphaned = false;
                    break;
                }
            }
            member = member->next;
        } while (member != scheduler_get_process_list());
    }
    scheduler_big_unlock_irqrestore(flags);
    return orphaned;
}

// A controlling terminal's background-job rules. SIGTTIN cannot be ignored
// into a usable read, while a blocked/ignored SIGTTOU lets output proceed.
int64_t pty_background_result(Pty *p, Process *current, int sig, bool jobctl_ioctl = false)
{
    if (!current || p->session == 0 || p->foreground == 0 || current->sid != p->session ||
        current->pgid == p->foreground) {
        return 0;
    }
    // A session leader must be able to restore foreground ownership after a
    // job completes, even though its own group has no parent in the session.
    if (pty_group_orphaned(current) && !(jobctl_ioctl && current->sid == current->pid))
        return -EIO;
    const bool suppressed = signal_explicitly_ignored(current, sig) ||
                            (__atomic_load_n(&current->signals.blocked, __ATOMIC_ACQUIRE) & (1ULL << sig)) != 0;
    if (suppressed)
        return sig == SIGTTIN ? -EIO : 0;
    (void)sys_kill(-static_cast<int64_t>(current->pgid), sig);
    return -EINTR;
}

int64_t slave_read(VNode *, void *buf, uint64_t count, uint64_t, File *file)
{
    if (count == 0)
        return 0;
    if (count > UINT32_MAX)
        count = UINT32_MAX;
    Pty *p = static_cast<Pty *>(file->vnode->fs_data);
    Process *current = process_get_current();
    auto *out = static_cast<uint8_t *>(buf);
    const bool canonical = (p->tio.c_lflag & ICANON) != 0;
    const uint32_t minimum = canonical ? 1 : p->tio.c_cc[VMIN];
    const uint32_t timeout = canonical ? 0 : p->tio.c_cc[VTIME];
    uint64_t timeout_ticks = timeout != 0 ? (static_cast<uint64_t>(timeout) * timer_get_frequency() + 9) / 10 : 0;
    if (timeout != 0 && timeout_ticks == 0)
        timeout_ticks = 1;
    uint64_t deadline = 0;
    uint32_t observed_count = 0;

    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    const int64_t background = pty_background_result(p, current, SIGTTIN);
    if (background != 0) {
        spinlock_release_irqrestore(&p->lock, flags);
        return background;
    }
    for (;;) {
        if (p->to_slave.count >= (minimum != 0 ? minimum : 1)) {
            const uint32_t n = queue_pop(&p->to_slave, out, static_cast<uint32_t>(count));
            spinlock_release_irqrestore(&p->lock, flags);
            return n;
        }
        if (canonical && p->eof_pending) {
            p->eof_pending = false;
            spinlock_release_irqrestore(&p->lock, flags);
            return 0;
        }
        if (p->master_closed) {
            spinlock_release_irqrestore(&p->lock, flags);
            return 0;
        }
        if (!canonical && minimum == 0 && timeout == 0) {
            spinlock_release_irqrestore(&p->lock, flags);
            return 0;
        }

        const uint64_t now = timer_get_ticks();
        if (!canonical && timeout != 0 &&
            ((minimum != 0 && p->to_slave.count != observed_count && p->to_slave.count != 0) ||
             (minimum == 0 && deadline == 0))) {
            observed_count = p->to_slave.count;
            deadline = now + timeout_ticks;
        }
        if (!canonical && ((minimum == 0 && timeout != 0 && now >= deadline) ||
                           (minimum != 0 && p->to_slave.count != 0 && timeout != 0 && now >= deadline))) {
            if (p->to_slave.count != 0) {
                const uint32_t n = queue_pop(&p->to_slave, out, static_cast<uint32_t>(count));
                spinlock_release_irqrestore(&p->lock, flags);
                return n;
            }
            spinlock_release_irqrestore(&p->lock, flags);
            return 0;
        }
        if (file->flags & O_NONBLOCK) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -EAGAIN;
        }
        if (scheduler_signal_pending(current)) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -EINTR;
        }

        const bool timed = timeout != 0 && (minimum == 0 || p->to_slave.count != 0);
        if (timed && !scheduler_note_wake_deadline(current, deadline)) {
            spinlock_release_irqrestore(&p->lock, flags);
            return -ENOMEM;
        }
        scheduler_wait(&p->to_slave.data_wait, &p->lock);
        if (timed)
            scheduler_clear_wake_deadline(current);
    }
}

int64_t master_write(VNode *, const void *buf, uint64_t count, uint64_t, File *file)
{
    const auto *in = static_cast<const uint8_t *>(buf);
    Pty *p = static_cast<Pty *>(file->vnode->fs_data);
    uint64_t done = 0;
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    while (done < count) {
        if (p->slave_ever_open && p->slave_refs == 0) {
            spinlock_release_irqrestore(&p->lock, flags);
            return done != 0 ? static_cast<int64_t>(done) : -EIO;
        }
        if (master_input_char(p, in[done])) {
            done++;
            continue;
        }
        if (file->flags & O_NONBLOCK) {
            spinlock_release_irqrestore(&p->lock, flags);
            return done != 0 ? static_cast<int64_t>(done) : -EAGAIN;
        }
        if (scheduler_signal_pending(process_get_current())) {
            spinlock_release_irqrestore(&p->lock, flags);
            return done != 0 ? static_cast<int64_t>(done) : -EINTR;
        }
        scheduler_wait(&p->to_slave.space_wait, &p->lock);
    }
    spinlock_release_irqrestore(&p->lock, flags);
    return static_cast<int64_t>(done);
}

int64_t slave_write(VNode *, const void *buf, uint64_t count, uint64_t, File *file)
{
    const auto *in = static_cast<const uint8_t *>(buf);
    Pty *p = static_cast<Pty *>(file->vnode->fs_data);
    uint64_t done = 0;
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    while (done < count) {
        if (p->master_closed) {
            spinlock_release_irqrestore(&p->lock, flags);
            return done != 0 ? static_cast<int64_t>(done) : -EIO;
        }
        if (p->tio.c_lflag & TOSTOP) {
            const int64_t background = pty_background_result(p, process_get_current(), SIGTTOU);
            if (background != 0) {
                spinlock_release_irqrestore(&p->lock, flags);
                return done != 0 ? static_cast<int64_t>(done) : background;
            }
        }
        if (p->stopped) {
            if (file->flags & O_NONBLOCK) {
                spinlock_release_irqrestore(&p->lock, flags);
                return done != 0 ? static_cast<int64_t>(done) : -EAGAIN;
            }
            if (scheduler_signal_pending(process_get_current())) {
                spinlock_release_irqrestore(&p->lock, flags);
                return done != 0 ? static_cast<int64_t>(done) : -EINTR;
            }
            scheduler_wait(&p->to_master.space_wait, &p->lock);
            continue;
        }

        // Push an entire ordinary span with one wake. Only ONLCR expansion
        // needs to split at a newline; large writes no longer wake once per byte.
        const bool expand_nl = in[done] == '\n' && (p->tio.c_oflag & OPOST) && (p->tio.c_oflag & ONLCR);
        uint64_t span = 1;
        if (!expand_nl) {
            if (p->tio.c_oflag & OPOST && p->tio.c_oflag & ONLCR) {
                while (done + span < count && in[done + span] != '\n')
                    span++;
            } else {
                span = count - done;
            }
        }
        if (span > UINT32_MAX)
            span = UINT32_MAX;
        uint32_t pushed = 0;
        if (expand_nl) {
            if (p->to_master.count > kQueueCapacity - 2)
                goto full;
            const uint8_t cr = '\r';
            (void)queue_push(&p->to_master, &cr, 1);
        }
        pushed = queue_push(&p->to_master, in + done, static_cast<uint32_t>(span));
        done += pushed;
        if (pushed == span)
            continue;

    full:
        if (file->flags & O_NONBLOCK) {
            spinlock_release_irqrestore(&p->lock, flags);
            return done != 0 ? static_cast<int64_t>(done) : -EAGAIN;
        }
        if (scheduler_signal_pending(process_get_current())) {
            spinlock_release_irqrestore(&p->lock, flags);
            return done != 0 ? static_cast<int64_t>(done) : -EINTR;
        }
        scheduler_wait(&p->to_master.space_wait, &p->lock);
    }
    spinlock_release_irqrestore(&p->lock, flags);
    return static_cast<int64_t>(done);
}

int master_poll(VNode *node, File *, uint32_t events, uint32_t *revents)
{
    Pty *p = static_cast<Pty *>(node->fs_data);
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    uint32_t ready = 0;
    if (p->to_master.count != 0)
        ready |= EPOLLIN;
    if (p->to_slave.count < kQueueCapacity && !(p->slave_ever_open && p->slave_refs == 0))
        ready |= EPOLLOUT;
    if (p->slave_ever_open && p->slave_refs == 0)
        ready |= EPOLLIN | EPOLLHUP;
    spinlock_release_irqrestore(&p->lock, flags);
    *revents = ready & events;
    return 0;
}

int slave_poll(VNode *node, File *, uint32_t events, uint32_t *revents)
{
    Pty *p = static_cast<Pty *>(node->fs_data);
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    uint32_t ready = 0;
    if (p->to_slave.count != 0 || p->eof_pending)
        ready |= EPOLLIN;
    if (p->to_master.count < kQueueCapacity && !p->master_closed && !p->stopped)
        ready |= EPOLLOUT;
    if (p->master_closed)
        ready |= EPOLLIN | EPOLLHUP;
    spinlock_release_irqrestore(&p->lock, flags);
    *revents = ready & events;
    return 0;
}

template <typename T>
bool read_user(T *out, const T *ptr)
{
    if (!validate_user_ptr(ptr, sizeof(T), false))
        return false;
    KSTAC();
    const bool copied = safe_copy_from_user(out, ptr, sizeof(T));
    KCLAC();
    return copied;
}

template <typename T>
bool write_user(T *ptr, const T &value)
{
    if (!validate_user_ptr(ptr, sizeof(T), true))
        return false;
    KSTAC();
    const bool copied = safe_copy_to_user(ptr, &value, sizeof(value));
    KCLAC();
    return copied;
}

bool pty_pgrp_in_session(int pgid, uint64_t sid)
{
    if (pgid <= 0 || sid == 0)
        return false;
    const uint64_t flags = scheduler_big_lock_irqsave();
    bool found = false;
    Process *scan = scheduler_get_process_list();
    if (scan) {
        do {
            if (scan->state != ProcessState_Zombie && scan->pgid == static_cast<uint64_t>(pgid) && scan->sid == sid) {
                found = true;
                break;
            }
            scan = scan->next;
        } while (scan != scheduler_get_process_list());
    }
    scheduler_big_unlock_irqrestore(flags);
    return found;
}

int pty_ioctl(VNode *node, File *file, uint64_t cmd, uint64_t arg)
{
    Pty *p = static_cast<Pty *>(node->fs_data);
    const bool master = node->ops == &g_master_ops;
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    int result = 0;

    switch (cmd) {
        case TCGETS:
            result = write_user(reinterpret_cast<termios *>(arg), p->tio) ? 0 : -EFAULT;
            break;
        case TCSETS:
        case TCSETSW:
        case TCSETSF: {
            const int64_t background = pty_background_result(p, process_get_current(), SIGTTOU, true);
            if (background != 0) {
                result = background;
                break;
            }
            termios next = {};
            if (!read_user(&next, reinterpret_cast<const termios *>(arg))) {
                result = -EFAULT;
                break;
            }
            if (cmd != TCSETS) {
                while (p->to_master.count != 0) {
                    if (p->master_closed) {
                        result = -EIO;
                        break;
                    }
                    if (scheduler_signal_pending(process_get_current())) {
                        result = -EINTR;
                        break;
                    }
                    scheduler_wait(&p->to_master.space_wait, &p->lock);
                }
                if (result != 0)
                    break;
            }
            p->tio = next;
            if (cmd == TCSETSF) {
                p->to_slave.read_pos = p->to_slave.write_pos = p->to_slave.count = 0;
                p->line_len = 0;
                p->eof_pending = false;
                wake_pair(p);
            }
            break;
        }
        case TIOCGWINSZ:
            result = write_user(reinterpret_cast<winsize *>(arg), p->win) ? 0 : -EFAULT;
            break;
        case TIOCSWINSZ: {
            const int64_t background = pty_background_result(p, process_get_current(), SIGTTOU, true);
            if (background != 0) {
                result = background;
                break;
            }
            winsize next = {};
            if (!read_user(&next, reinterpret_cast<const winsize *>(arg))) {
                result = -EFAULT;
                break;
            }
            if (p->win.ws_row != next.ws_row || p->win.ws_col != next.ws_col || p->win.ws_xpixel != next.ws_xpixel ||
                p->win.ws_ypixel != next.ws_ypixel) {
                p->win = next;
                pty_signal(p, SIGWINCH);
            }
            break;
        }
        case TIOCGPGRP: {
            const int pgid = static_cast<int>(p->foreground);
            result = write_user(reinterpret_cast<int *>(arg), pgid) ? 0 : -EFAULT;
            break;
        }
        case TIOCSPGRP: {
            int pgid = 0;
            if (!read_user(&pgid, reinterpret_cast<const int *>(arg))) {
                result = -EFAULT;
                break;
            }
            Process *current = process_get_current();
            const int64_t background = pty_background_result(p, current, SIGTTOU, true);
            if (background != 0) {
                result = background;
                break;
            }
            if (!current || (p->session != 0 && p->session != current->sid) ||
                !pty_pgrp_in_session(pgid, p->session != 0 ? p->session : current->sid)) {
                result = -EPERM;
                break;
            }
            p->foreground = static_cast<uint64_t>(pgid);
            break;
        }
        case TIOCGSID: {
            const int sid = static_cast<int>(p->session);
            result = write_user(reinterpret_cast<int *>(arg), sid) ? 0 : -EFAULT;
            break;
        }
        case TIOCSCTTY: {
            if (master) {
                result = -ENOTTY;
                break;
            }
            Process *current = process_get_current();
            if (!current || current->sid != current->pid || current->pgid != current->pid ||
                (p->session != 0 && p->session != current->sid)) {
                result = -EPERM;
                break;
            }
            const uint64_t slot_flags = spinlock_acquire_irqsave(&g_pty_slot_lock);
            for (Pty &other : g_ptys) {
                if (&other == p)
                    continue;
                const uint64_t session = __atomic_load_n(&other.session, __ATOMIC_ACQUIRE);
                if (__atomic_load_n(&other.in_use, __ATOMIC_ACQUIRE) &&
                    !__atomic_load_n(&other.master_closed, __ATOMIC_ACQUIRE) && session == current->sid &&
                    __atomic_load_n(&other.slave_refs, __ATOMIC_ACQUIRE) != 0) {
                    result = -EPERM;
                    break;
                }
            }
            if (result == 0) {
                p->session = current->sid;
                if (p->foreground == 0)
                    p->foreground = current->pgid;
            }
            spinlock_release_irqrestore(&g_pty_slot_lock, slot_flags);
            break;
        }
        case TIOCGPTN:
            if (!master) {
                result = -ENOTTY;
                break;
            }
            result = write_user(reinterpret_cast<int *>(arg), static_cast<int>(p - g_ptys)) ? 0 : -EFAULT;
            break;
        case TIOCSPTLCK: {
            if (!master) {
                result = -ENOTTY;
                break;
            }
            int locked = 0;
            if (!read_user(&locked, reinterpret_cast<const int *>(arg))) {
                result = -EFAULT;
                break;
            }
            p->locked = locked != 0;
            break;
        }
        case TIOCGPTPEER: {
            if (!master) {
                result = -ENOTTY;
                break;
            }
            if (p->locked) {
                result = -EACCES;
                break;
            }
            const uint32_t id = static_cast<uint32_t>(p - g_ptys);
            spinlock_release_irqrestore(&p->lock, flags);
            VNode *slave = pty_open_slave(id);
            if (!slave)
                return -EIO;
            File *opened = file_create(slave, file->flags);
            if (!opened) {
                vfs_close_vnode(slave);
                return -ENOMEM;
            }
            const int fd = fd_install(opened, 0, false);
            file_release(opened);
            return fd;
        }
        default:
            result = -ENOTTY;
            break;
    }

    spinlock_release_irqrestore(&p->lock, flags);
    return result;
}

void master_close(VNode *node)
{
    Pty *p = static_cast<Pty *>(node->fs_data);
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    p->master_closed = true;
    if (p->slave_refs == 0)
        p->in_use = false;
    pty_signal(p, SIGHUP);
    wake_pair(p);
    spinlock_release_irqrestore(&p->lock, flags);
}

void slave_close(VNode *node)
{
    Pty *p = static_cast<Pty *>(node->fs_data);
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    if (p->slave_refs != 0)
        p->slave_refs--;
    if (p->slave_refs == 0 && p->master_closed)
        p->in_use = false;
    wake_pair(p);
    spinlock_release_irqrestore(&p->lock, flags);
}

VNode *make_node(Pty *p, bool master)
{
    VNode *node = vfs_create_vnode(vfs_next_device_id(), 0, false, master ? &g_master_ops : &g_slave_ops, p);
    if (!node)
        return nullptr;
    Process *current = process_get_current();
    node->uid = current ? current->uid : 0;
    node->gid = current ? current->gid : 0;
    node->mode = S_IFCHR | 0600;
    node->rdev = vfs_next_device_id();
    return node;
}

} // namespace

uint32_t pty_slot_count()
{
    return kMaxPtys;
}

bool pty_slot_in_use(uint32_t id)
{
    if (id >= kMaxPtys)
        return false;
    return __atomic_load_n(&g_ptys[id].in_use, __ATOMIC_ACQUIRE);
}

VNode *pty_create_master()
{
    uint64_t flags = spinlock_acquire_irqsave(&g_pty_slot_lock);
    Pty *found = nullptr;
    for (uint32_t i = 0; i < kMaxPtys; i++) {
        if (!g_ptys[i].in_use) {
            found = &g_ptys[i];
            break;
        }
    }
    if (!found) {
        spinlock_release_irqrestore(&g_pty_slot_lock, flags);
        return nullptr;
    }

    kstring::zero_memory(found, sizeof(Pty));
    found->lock = SPINLOCK_INIT;
    found->in_use = true;
    found->locked = true;
    default_termios(found);
    spinlock_release_irqrestore(&g_pty_slot_lock, flags);
    VNode *node = make_node(found, true);
    if (!node) {
        flags = spinlock_acquire_irqsave(&g_pty_slot_lock);
        found->in_use = false;
        spinlock_release_irqrestore(&g_pty_slot_lock, flags);
    }
    return node;
}

VNode *pty_open_slave(uint32_t id)
{
    if (id >= kMaxPtys)
        return nullptr;
    Pty *p = &g_ptys[id];
    uint64_t flags = spinlock_acquire_irqsave(&p->lock);
    if (!p->in_use || p->master_closed || p->locked) {
        spinlock_release_irqrestore(&p->lock, flags);
        return nullptr;
    }
    const bool had_slave = p->slave_ever_open;
    p->slave_refs++;
    p->slave_ever_open = true;
    spinlock_release_irqrestore(&p->lock, flags);

    VNode *node = make_node(p, false);
    if (!node) {
        flags = spinlock_acquire_irqsave(&p->lock);
        p->slave_refs--;
        p->slave_ever_open = had_slave;
        wake_pair(p);
        spinlock_release_irqrestore(&p->lock, flags);
    }
    return node;
}

VNode *pty_open_controlling()
{
    Process *current = process_get_current();
    if (!current)
        return nullptr;
    for (uint32_t i = 0; i < kMaxPtys; i++) {
        Pty *p = &g_ptys[i];
        uint64_t flags = spinlock_acquire_irqsave(&p->lock);
        const bool match =
            p->in_use && !p->master_closed && p->session != 0 && p->session == current->sid && p->slave_refs != 0;
        spinlock_release_irqrestore(&p->lock, flags);
        if (match)
            return pty_open_slave(i);
    }
    return nullptr;
}

void pty_init_ops()
{
    g_master_ops = {.read = master_read,
                    .write = master_write,
                    .getdent = nullptr,
                    .poll = master_poll,
                    .ioctl = pty_ioctl,
                    .lookup = nullptr,
                    .create = nullptr,
                    .mkdir = nullptr,
                    .unlink = nullptr,
                    .rename = nullptr,
                    .truncate = nullptr,
                    .sync = nullptr,
                    .close = master_close};
    g_slave_ops = {.read = slave_read,
                   .write = slave_write,
                   .getdent = nullptr,
                   .poll = slave_poll,
                   .ioctl = pty_ioctl,
                   .lookup = nullptr,
                   .create = nullptr,
                   .mkdir = nullptr,
                   .unlink = nullptr,
                   .rename = nullptr,
                   .truncate = nullptr,
                   .sync = nullptr,
                   .close = slave_close};
}
