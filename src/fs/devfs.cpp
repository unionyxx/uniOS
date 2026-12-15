#include <kernel/fs/devfs.h>
#include <kernel/fs/pty.h>
#include <kernel/fs/vfs.h>
#include <libk/kstring.h>
#include <uapi/dirent.h>
#include <uapi/errno.h>

namespace {

VNode *dev_lookup(VNode *, const char *name)
{
    if (kstring::strcmp(name, "ptmx") == 0)
        return pty_create_master();
    if (kstring::strcmp(name, "tty") == 0)
        return pty_open_controlling();
    return nullptr;
}

int dev_getdent(VNode *, uint64_t index, VfsDirent *out)
{
    static constexpr const char *names[] = {"ptmx", "pts", "tty"};
    if (index >= sizeof(names) / sizeof(names[0]))
        return -ENOENT;
    kstring::zero_memory(out, sizeof(*out));
    out->ino = index + 1;
    out->type = index == 1 ? DT_DIR : DT_CHR;
    kstring::strncpy(out->name, names[index], sizeof(out->name) - 1);
    return 0;
}

VNode *pts_lookup(VNode *, const char *name)
{
    if (!name || *name == '\0')
        return nullptr;
    uint32_t id = 0;
    for (const char *p = name; *p; p++) {
        if (*p < '0' || *p > '9')
            return nullptr;
        const uint32_t digit = static_cast<uint32_t>(*p - '0');
        if (id > (UINT32_MAX - digit) / 10)
            return nullptr;
        id = id * 10 + digit;
    }
    return pty_open_slave(id);
}

int pts_getdent(VNode *, uint64_t index, VfsDirent *out)
{
    uint32_t seen = 0;
    for (uint32_t id = 0; id < pty_slot_count(); id++) {
        // Opening the directory does not pin a PTY. An entry can disappear
        // between readdir and open, which is normal devfs behavior.
        if (!pty_slot_in_use(id))
            continue;
        if (seen++ != index)
            continue;
        kstring::zero_memory(out, sizeof(*out));
        out->ino = id + 1;
        out->type = DT_CHR;
        char name[12];
        size_t pos = sizeof(name) - 1;
        name[pos] = '\0';
        do {
            name[--pos] = static_cast<char>('0' + id % 10);
            id /= 10;
        } while (id != 0);
        kstring::strncpy(out->name, name + pos, sizeof(out->name) - 1);
        return 0;
    }
    return -ENOENT;
}

VNodeOps dev_dir_ops = {.read = nullptr,
                        .write = nullptr,
                        .getdent = dev_getdent,
                        .poll = nullptr,
                        .ioctl = nullptr,
                        .lookup = dev_lookup,
                        .create = nullptr,
                        .mkdir = nullptr,
                        .unlink = nullptr,
                        .rename = nullptr,
                        .truncate = nullptr,
                        .sync = nullptr,
                        .close = nullptr};

VNodeOps pts_dir_ops = {.read = nullptr,
                        .write = nullptr,
                        .getdent = pts_getdent,
                        .poll = nullptr,
                        .ioctl = nullptr,
                        .lookup = pts_lookup,
                        .create = nullptr,
                        .mkdir = nullptr,
                        .unlink = nullptr,
                        .rename = nullptr,
                        .truncate = nullptr,
                        .sync = nullptr,
                        .close = nullptr};

} // namespace

int devfs_init()
{
    pty_init_ops();
    VNode *dev = vfs_create_vnode(1, 0, true, &dev_dir_ops, nullptr);
    VNode *pts = dev ? vfs_create_vnode(1, 0, true, &pts_dir_ops, nullptr) : nullptr;
    if (!dev || !pts) {
        if (dev)
            vfs_close_vnode(dev);
        if (pts)
            vfs_close_vnode(pts);
        return -ENOMEM;
    }
    int result = vfs_mount("/dev", dev);
    if (result == 0)
        result = vfs_mount("/dev/pts", pts);
    return result;
}
