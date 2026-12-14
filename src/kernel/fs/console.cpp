#include <drivers/class/hid/input.h>
#include <kernel/arch/x86_64/serial.h>
#include <kernel/debug.h>
#include <kernel/fs/vfs.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/sync/spinlock.h>
#include <libk/kstring.h>
#include <uapi/errno.h>

// Kernel console device: the stdin, stdout and stderr of every new process.
// Input is the merged keyboard stream plus the serial port; output goes to
// the serial log, or to the boot log while boot logging is on.

static VNode *g_console_node;
static Spinlock g_console_lock = SPINLOCK_INIT;

static bool console_has_input()
{
    return input_keyboard_has_char() || serial_has_char();
}

static int64_t console_read(VNode *, void *buf, uint64_t size, uint64_t, File *file)
{
    Process *p = process_get_current();
    if (size == 0)
        return 0;
    auto *out = static_cast<uint8_t *>(buf);

    while (true) {
        input_poll();
        uint64_t n = 0;
        while (n < size) {
            char c;
            if (input_keyboard_has_char())
                c = input_keyboard_get_char();
            else if (serial_has_char())
                c = serial_getc();
            else
                break;
            out[n++] = static_cast<uint8_t>(c);
        }
        if (n > 0)
            return static_cast<int64_t>(n);
        if ((file->flags & O_NONBLOCK) != 0)
            return -EAGAIN;
        // A pending signal must not be slept through: return EINTR so the
        // return-to-user path can deliver it.
        if (scheduler_signal_pending(p))
            return -EINTR;

        // Keyboard and serial producers call scheduler_notify_input_waiters()
        // after they enqueue, which wakes this queue; the recheck closes the
        // window between the last poll and the park.
        const uint64_t flags = interrupts_save_disable();
        scheduler_wait_rechecked(
            &p->event_wait_queue, nullptr, [](void *) -> bool { return console_has_input(); }, nullptr);
        interrupts_restore(flags);
    }
}

static int64_t console_write(VNode *, const void *buf, uint64_t size, uint64_t, File *)
{
    const auto *in = static_cast<const uint8_t *>(buf);

    if (g_boot_user_stdout_to_framebuffer) {
        // Boot log: lines that carry a "[...]" prefix are printed raw, the
        // rest is logged at Info (klog appends its own newline).
        char line[520];
        uint64_t n = size < sizeof(line) - 1 ? size : sizeof(line) - 1;
        kstring::memcpy(line, in, static_cast<size_t>(n));
        line[n] = '\0';
        if (n > 0 && line[0] == '[') {
            kprintf("%s", line);
            return static_cast<int64_t>(size);
        }
        if (n > 0 && line[n - 1] == '\n')
            line[--n] = '\0';
        if (n > 0)
            klog(LogModule::Boot, LogLevel::Info, nullptr, "%s", line);
        return static_cast<int64_t>(size);
    }

    // GUI mode: the window manager owns the framebuffer, so console output
    // goes to the serial log only, interleaved with kernel log lines.
    uint64_t flags = spinlock_acquire_irqsave(&g_debug_lock);
    for (uint64_t i = 0; i < size; i++)
        serial_putc(static_cast<char>(in[i]));
    spinlock_release_irqrestore(&g_debug_lock, flags);
    return static_cast<int64_t>(size);
}

static int console_poll(VNode *, File *, uint32_t events, uint32_t *revents)
{
    uint32_t ready = 0;
    if ((events & EPOLLIN) != 0 && console_has_input())
        ready |= EPOLLIN;
    if ((events & EPOLLOUT) != 0)
        ready |= EPOLLOUT;
    *revents = ready;
    return 0;
}

static VNodeOps console_ops = {.read = console_read,
                               .write = console_write,
                               .getdent = nullptr,
                               .poll = console_poll,
                               .ioctl = nullptr,
                               .lookup = nullptr,
                               .create = nullptr,
                               .mkdir = nullptr,
                               .unlink = nullptr,
                               .rename = nullptr,
                               .truncate = nullptr,
                               .sync = nullptr,
                               .close = nullptr};

VNode *console_open_vnode()
{
    // One shared node; every open file over the console holds a reference.
    uint64_t flags = spinlock_acquire_irqsave(&g_console_lock);
    if (!g_console_node) {
        g_console_node = vfs_create_vnode(0, 0, false, &console_ops, nullptr);
        if (g_console_node) {
            g_console_node->mode = S_IFCHR | 0620;
            g_console_node->rdev = vfs_next_device_id();
            g_console_node->nlink = 1;
        }
    }
    VNode *node = g_console_node;
    if (node)
        __sync_fetch_and_add(&node->ref_count, 1);
    spinlock_release_irqrestore(&g_console_lock, flags);
    return node;
}
