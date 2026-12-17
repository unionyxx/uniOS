#include <kernel/fs/unixfs.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/sync/spinlock.h>
#include <libk/kstring.h>
#include <uapi/dirent.h>
#include <uapi/errno.h>

#include "../net/socket_internal.h"

namespace {

struct UnixfsEntry
{
    UnixfsEntry *next;
    VNode *node;
    UnixSocket *socket;
    char name[256];
};

Spinlock g_entries_lock = SPINLOCK_INIT;
UnixfsEntry *g_entries;
extern VNodeOps unixfs_socket_ops;

VNode *unixfs_lookup(VNode *, const char *name)
{
    if (!name)
        return nullptr;
    const uint64_t flags = spinlock_acquire_irqsave(&g_entries_lock);
    for (UnixfsEntry *entry = g_entries; entry; entry = entry->next) {
        if (kstring::strcmp(entry->name, name) != 0)
            continue;
        __sync_fetch_and_add(&entry->node->ref_count, 1);
        VNode *node = entry->node;
        spinlock_release_irqrestore(&g_entries_lock, flags);
        return node;
    }
    spinlock_release_irqrestore(&g_entries_lock, flags);
    return nullptr;
}

int unixfs_getdent(VNode *, uint64_t index, VfsDirent *out)
{
    const uint64_t flags = spinlock_acquire_irqsave(&g_entries_lock);
    UnixfsEntry *entry = g_entries;
    while (entry && index != 0) {
        entry = entry->next;
        index--;
    }
    if (!entry) {
        spinlock_release_irqrestore(&g_entries_lock, flags);
        return -ENOENT;
    }

    kstring::zero_memory(out, sizeof(*out));
    out->ino = entry->node->inode_id;
    out->type = DT_SOCK;
    kstring::strncpy(out->name, entry->name, sizeof(out->name) - 1);
    spinlock_release_irqrestore(&g_entries_lock, flags);
    return 0;
}

void unixfs_socket_close(VNode *node)
{
    auto *entry = static_cast<UnixfsEntry *>(node->fs_data);
    if (!entry)
        return;
    node->fs_data = nullptr;
    unix_socket_unref(entry->socket);
    free(entry);
}

int unixfs_create_socket(VNode *, const char *name, void *socket)
{
    if (!name || name[0] == '\0' || kstring::strlen(name) > 255 || !socket)
        return -EINVAL;

    auto *entry = static_cast<UnixfsEntry *>(malloc(sizeof(UnixfsEntry)));
    if (!entry)
        return -ENOMEM;
    kstring::zero_memory(entry, sizeof(*entry));
    kstring::strncpy(entry->name, name, sizeof(entry->name) - 1);
    entry->socket = static_cast<UnixSocket *>(socket);
    entry->node = vfs_create_vnode(vfs_next_device_id(), 0, false, &unixfs_socket_ops, entry);
    if (!entry->node) {
        free(entry);
        return -ENOMEM;
    }

    entry->node->mode = S_IFSOCK | 0777;
    unix_socket_ref(entry->socket);

    const uint64_t flags = spinlock_acquire_irqsave(&g_entries_lock);
    for (UnixfsEntry *it = g_entries; it; it = it->next) {
        if (kstring::strcmp(it->name, name) == 0) {
            spinlock_release_irqrestore(&g_entries_lock, flags);
            vfs_close_vnode(entry->node);
            return -EADDRINUSE;
        }
    }
    entry->next = g_entries;
    g_entries = entry;
    spinlock_release_irqrestore(&g_entries_lock, flags);
    return 0;
}

int unixfs_unlink(VNode *, const char *name)
{
    if (!name)
        return -ENOENT;
    const uint64_t flags = spinlock_acquire_irqsave(&g_entries_lock);
    UnixfsEntry **link = &g_entries;
    while (*link && kstring::strcmp((*link)->name, name) != 0)
        link = &(*link)->next;
    if (!*link) {
        spinlock_release_irqrestore(&g_entries_lock, flags);
        return -ENOENT;
    }

    UnixfsEntry *entry = *link;
    *link = entry->next;
    entry->next = nullptr;
    VNode *node = entry->node;
    spinlock_release_irqrestore(&g_entries_lock, flags);

    // The directory owns this vnode reference. Dropping it also drops the
    // namespace's UnixSocket reference once transient lookups have drained.
    vfs_close_vnode(node);
    return 0;
}

// A socket name exists only as its node, so a change to the node is the
// stored change. Its mode decides who may send to it.
static int unixfs_setattr(VNode *node, const VfsAttrs *attrs, uint32_t mask)
{
    if (mask & VFS_ATTR_MODE)
        node->mode = (node->mode & S_IFMT) | (attrs->mode & 07777u);
    if (mask & VFS_ATTR_ATIME)
        node->atime = attrs->atime;
    if (mask & VFS_ATTR_MTIME)
        node->mtime = attrs->mtime;
    return 0;
}

VNodeOps unixfs_dir_ops = {.read = nullptr,
                           .write = nullptr,
                           .getdent = unixfs_getdent,
                           .poll = nullptr,
                           .ioctl = nullptr,
                           .lookup = unixfs_lookup,
                           .create = nullptr,
                           .mkdir = nullptr,
                           .unlink = unixfs_unlink,
                           .rename = nullptr,
                           .truncate = nullptr,
                           .sync = nullptr,
                           .close = nullptr,
                           .create_socket = unixfs_create_socket};

VNodeOps unixfs_socket_ops = {.read = nullptr,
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
                              .setattr = unixfs_setattr,
                              .sync = nullptr,
                              .close = unixfs_socket_close,
                              .create_socket = nullptr};

} // namespace

[[nodiscard]] UnixSocket *unixfs_socket_from_vnode(VNode *node)
{
    if (!node || node->ops != &unixfs_socket_ops || !node->fs_data)
        return nullptr;
    auto *entry = static_cast<UnixfsEntry *>(node->fs_data);
    unix_socket_ref(entry->socket);
    return entry->socket;
}

int unixfs_init()
{
    VNode *root = vfs_create_vnode(vfs_next_device_id(), 0, true, &unixfs_dir_ops, nullptr);
    if (!root)
        return -ENOMEM;
    root->mode = S_IFDIR | 0777;
    const int result = vfs_mount("/tmp", root);
    if (result != 0)
        vfs_close_vnode(root);
    return result;
}
