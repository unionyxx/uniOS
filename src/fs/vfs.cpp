#include <kernel/debug.h>
#include <kernel/fs/block_dev.h>
#include <kernel/fs/fat32.h>
#include <kernel/fs/storage_guard.h>
#include <kernel/fs/unifs.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vmm.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/sync/spinlock.h>
#include <kernel/syscall.h>
#include <kernel/time/wallclock.h>
#include <libk/kstd.h>
#include <libk/kstring.h>
#include <uapi/dirent.h>
#include <uapi/errno.h>

using kstd::KBuffer;
using kstd::unique_ptr;
using kstring::string_view;

constexpr size_t MAX_CACHE_PAGES = 512;

struct PageCacheEntry
{
    VNode *vnode;   // Associated VNode (keeps it pinned if dirty/valid, unless closed)
    VNodeOps *ops;  // Checked against fat32_file_ops/unifs_file_ops
    char path[256]; // UniFS path; FAT32 identity comes from the vnode's stable directory location

    uint64_t page_index; // Offset / 4096
    uint64_t file_size;  // Logical EOF shared by every vnode naming this file
    // PMM-owned page in the HHDM. The cache holds its base frame reference;
    // file mappings take additional references through the page tables.
    uint8_t *data;
    bool dirty;
    uint64_t write_generation;
    uint64_t last_access;
    bool valid;
    // In-flight users (read memcpy, write memcpy, writeback): a pinned entry
    // cannot be evicted or repurposed, so the raw pointer stays valid and the
    // (vnode, page) identity cannot change under its holder. 0 = unpinned.
    uint32_t pin_count;
};

static PageCacheEntry g_page_cache[MAX_CACHE_PAGES];
static uint64_t g_page_cache_tick = 0;
static Spinlock g_pc_lock = SPINLOCK_INIT;

static void vfs_close_vnode_impl(VNode *node, bool purge_cache);

struct MappedFileEntry
{
    VNode *canonical;
    uint64_t mapping_count;
    MappedFileEntry *next;
};

static MappedFileEntry *g_mapped_files = nullptr;
static Spinlock g_mapping_lock = SPINLOCK_INIT;

#ifdef DEBUG
static uint64_t g_pc_test_writeback_phys = 0;
static void (*g_pc_test_after_snapshot)() = nullptr;

void vfs_debug_writeback_after_snapshot(uint64_t phys, void (*hook)())
{
    g_pc_test_writeback_phys = phys;
    g_pc_test_after_snapshot = hook;
}
#endif

static uint64_t pc_data_phys(const PageCacheEntry &entry)
{
    return entry.data ? reinterpret_cast<uint64_t>(entry.data) - vmm_get_hhdm_offset() : 0;
}

static bool pc_entry_mapped(const PageCacheEntry &entry)
{
    const uint64_t phys = pc_data_phys(entry);
    return phys != 0 && pmm_get_refcount(reinterpret_cast<const void *>(phys)) > 1;
}

static void pc_release_data_locked(PageCacheEntry &entry)
{
    if (!entry.data)
        return;
    pmm_free_frame(reinterpret_cast<void *>(pc_data_phys(entry)));
    entry.data = nullptr;
}

static bool vfs_is_same_file(const VNode *a, const VNode *b)
{
    if (a == b)
        return true;
    if (!a || !b)
        return false;
    if (a->ops != b->ops)
        return false;
    if (a->ops == &fat32_file_ops)
        return fat32_vnodes_same_file(a, b);
    if (a->ops == &unifs_file_ops) {
        if (!a->fs_data || !b->fs_data)
            return false;
        return kstring::strcmp(static_cast<const char *>(a->fs_data), static_cast<const char *>(b->fs_data)) == 0;
    }
    return false;
}

// Scans every fd table for another open vnode naming the same file. The
// scheduler lock keeps the process and fd-table pointers stable; each table's
// own lock keeps its File and VNode alive across the identity check. Boolean
// callers need no reference. A caller keeping the returned alternate asks for
// a reference here, while the table lock still guarantees its lifetime.
static VNode *vfs_find_open_vnode_for(const VNode *like_node, bool take_ref = false)
{
    const uint64_t sched_flags = scheduler_big_lock_irqsave();
    Process *start = scheduler_get_process_list();
    VNode *result = nullptr;
    if (start) {
        Process *curr = start;
        do {
            FdTable *table = curr->fdtab;
            if (!table) {
                curr = curr->next;
                continue;
            }
            const uint64_t fd_flags = spinlock_acquire_irqsave(&table->lock);
            for (int i = 0; i < MAX_OPEN_FILES; i++) {
                File *file = table->fds[i].file;
                VNode *other = file ? file->vnode : nullptr;
                if (other && other != like_node && other->ref_count > 0 && vfs_is_same_file(other, like_node)) {
                    if (take_ref)
                        __sync_fetch_and_add(&other->ref_count, 1);
                    result = other;
                    break;
                }
            }
            spinlock_release_irqrestore(&table->lock, fd_flags);
            if (result)
                break;
            curr = curr->next;
        } while (curr != start);
    }
    scheduler_big_unlock_irqrestore(sched_flags);
    return result;
}

static bool pc_match(const PageCacheEntry &entry, const VNode *node)
{
    if (!entry.valid || !node)
        return false;
    if (entry.ops != node->ops)
        return false;
    if (node->ops == &fat32_file_ops)
        return entry.vnode && fat32_vnodes_same_file(entry.vnode, node);
    if (node->ops == &unifs_file_ops) {
        if (!node->fs_data)
            return false;
        return kstring::strcmp(entry.path, static_cast<const char *>(node->fs_data)) == 0;
    }
    return false;
}

static MappedFileEntry *mapping_find_locked(const VNode *node)
{
    for (MappedFileEntry *entry = g_mapped_files; entry; entry = entry->next) {
        if (entry->mapping_count != 0 && vfs_is_same_file(entry->canonical, node))
            return entry;
    }
    return nullptr;
}

static void mapping_note_file_size(VNode *node, uint64_t size)
{
    const uint64_t flags = spinlock_acquire_irqsave(&g_mapping_lock);
    for (MappedFileEntry *entry = g_mapped_files; entry; entry = entry->next) {
        if (entry->mapping_count != 0 && vfs_is_same_file(entry->canonical, node))
            entry->canonical->size = size;
    }
    spinlock_release_irqrestore(&g_mapping_lock, flags);
}

static void mapping_adopt_file_size(VNode *node)
{
    const uint64_t flags = spinlock_acquire_irqsave(&g_mapping_lock);
    MappedFileEntry *entry = mapping_find_locked(node);
    if (entry)
        node->size = entry->canonical->size;
    spinlock_release_irqrestore(&g_mapping_lock, flags);
}

static void pc_note_file_size(VNode *node, uint64_t size)
{
    const uint64_t flags = spinlock_acquire_irqsave(&g_pc_lock);
    for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
        PageCacheEntry &entry = g_page_cache[i];
        if (!pc_match(entry, node))
            continue;
        entry.file_size = size;
        if (entry.vnode)
            entry.vnode->size = size;
    }
    spinlock_release_irqrestore(&g_pc_lock, flags);
    mapping_note_file_size(node, size);
}

static void pc_adopt_file_size(VNode *node)
{
    if (!node || (node->ops != &fat32_file_ops && node->ops != &unifs_file_ops))
        return;
    const uint64_t flags = spinlock_acquire_irqsave(&g_pc_lock);
    for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
        const PageCacheEntry &entry = g_page_cache[i];
        if (pc_match(entry, node)) {
            node->size = entry.file_size;
            break;
        }
    }
    spinlock_release_irqrestore(&g_pc_lock, flags);
    mapping_adopt_file_size(node);
}

VNode *vfs_mapping_add(VNode *node)
{
    if (!node || node->is_dir || (node->ops != &fat32_file_ops && node->ops != &unifs_file_ops))
        return nullptr;

    MappedFileEntry *fresh = static_cast<MappedFileEntry *>(malloc(sizeof(MappedFileEntry)));
    if (!fresh)
        return nullptr;
    pc_adopt_file_size(node);

    const uint64_t flags = spinlock_acquire_irqsave(&g_mapping_lock);
    if (MappedFileEntry *entry = mapping_find_locked(node)) {
        entry->mapping_count++;
        VNode *canonical = entry->canonical;
        node->size = canonical->size;
        spinlock_release_irqrestore(&g_mapping_lock, flags);
        free(fresh);
        return canonical;
    }

    fresh->canonical = node;
    fresh->mapping_count = 1;
    fresh->next = g_mapped_files;
    g_mapped_files = fresh;
    __sync_fetch_and_add(&node->ref_count, 1);
    spinlock_release_irqrestore(&g_mapping_lock, flags);
    return node;
}

void vfs_mapping_ref(VNode *canonical)
{
    const uint64_t flags = spinlock_acquire_irqsave(&g_mapping_lock);
    MappedFileEntry *entry = mapping_find_locked(canonical);
    if (entry)
        entry->mapping_count++;
    spinlock_release_irqrestore(&g_mapping_lock, flags);
    if (!entry)
        KLOG(LogModule::Fs, LogLevel::Error, "vfs: mapping reference without a registration");
}

void vfs_mapping_close(VNode *canonical)
{
    if (!canonical)
        return;

    MappedFileEntry *removed = nullptr;
    const uint64_t flags = spinlock_acquire_irqsave(&g_mapping_lock);
    for (MappedFileEntry **link = &g_mapped_files; *link; link = &(*link)->next) {
        MappedFileEntry *entry = *link;
        if (entry->canonical != canonical)
            continue;
        if (entry->mapping_count > 1) {
            entry->mapping_count--;
            spinlock_release_irqrestore(&g_mapping_lock, flags);
            return;
        }
        *link = entry->next;
        removed = entry;
        break;
    }
    spinlock_release_irqrestore(&g_mapping_lock, flags);

    if (!removed) {
        KLOG(LogModule::Fs, LogLevel::Error, "vfs: mapping close without a registration");
        return;
    }
    free(removed);
    vfs_close_vnode(canonical);
}

bool vfs_file_has_mappings(const VNode *node)
{
    const uint64_t flags = spinlock_acquire_irqsave(&g_mapping_lock);
    const bool mapped = mapping_find_locked(node) != nullptr;
    spinlock_release_irqrestore(&g_mapping_lock, flags);
    return mapped;
}

static PageCacheEntry *pc_find_locked(const VNode *node, uint64_t page_index)
{
    for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
        if (g_page_cache[i].valid && g_page_cache[i].page_index == page_index && pc_match(g_page_cache[i], node)) {
            return &g_page_cache[i];
        }
    }
    return nullptr;
}

// Pin helpers: a pinned entry survives eviction and repurposing. Callers of
// pc_get_page() must pc_unpin_page() when done copying.
static void pc_unpin_page(PageCacheEntry *entry)
{
    if (!entry)
        return;
    uint64_t flags = spinlock_acquire_irqsave(&g_pc_lock);
    if (entry->pin_count > 0)
        entry->pin_count--;
    spinlock_release_irqrestore(&g_pc_lock, flags);
}

// True when a live cache entry for this node is in use (pinned) or carries
// unflushed data: such files must not be unlinked/truncated underneath the
// cache, or a later retry would write stale data into reallocated clusters.
static bool pc_file_busy(const VNode *node)
{
    uint64_t flags = spinlock_acquire_irqsave(&g_pc_lock);
    bool busy = false;
    for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
        if (g_page_cache[i].valid &&
            (g_page_cache[i].pin_count != 0 || g_page_cache[i].dirty || pc_entry_mapped(g_page_cache[i])) &&
            pc_match(g_page_cache[i], node)) {
            busy = true;
            break;
        }
    }
    spinlock_release_irqrestore(&g_pc_lock, flags);
    return busy;
}

// Writes back a dirty entry. The entry is pinned across the whole I/O (and
// holds its own reference on the node), so the identity cannot change while
// g_pc_lock is released; `dirty` clears only on a FULL write - a short write
// (disk full) keeps the page dirty for a later retry instead of silently
// dropping data the caller's write() already acknowledged.
static bool pc_flush_entry_unlocked(PageCacheEntry *entry, uint64_t &flags)
{
    if (!entry->valid || !entry->dirty)
        return true;

    VNode *node = entry->vnode;
    uint64_t offset = entry->page_index * 4096;
    if (offset >= node->size) {
        entry->dirty = false;
        return true;
    }

    uint64_t to_write = 4096;
    if (offset + to_write > node->size) {
        to_write = node->size - offset;
    }

    uint8_t *write_buf = static_cast<uint8_t *>(malloc(4096));
    if (!write_buf)
        return false;
    const uint64_t snapshot_generation = entry->write_generation;
    const bool mapped_at_snapshot = pc_entry_mapped(*entry);
    kstring::memcpy(write_buf, entry->data, 4096);

    entry->pin_count++;
    spinlock_release_irqrestore(&g_pc_lock, flags);

#ifdef DEBUG
    if (g_pc_test_after_snapshot && g_pc_test_writeback_phys == pc_data_phys(*entry)) {
        void (*hook)() = g_pc_test_after_snapshot;
        g_pc_test_after_snapshot = nullptr;
        g_pc_test_writeback_phys = 0;
        hook();
    }
#endif

    int64_t wres = node->ops->write(node, write_buf, to_write, offset, nullptr);
    free(write_buf);

    flags = spinlock_acquire_irqsave(&g_pc_lock);
    if (entry->pin_count > 0)
        entry->pin_count--;
    if (wres < 0 || static_cast<uint64_t>(wres) < to_write)
        return false;
    // A mapped page can change without taking the cache lock. If it was
    // mapped at the snapshot, or its generation changed during I/O, this
    // snapshot is not proof that every later store reached the device.
    if (!mapped_at_snapshot && !pc_entry_mapped(*entry) && entry->write_generation == snapshot_generation)
        entry->dirty = false;
    return true;
}

// Evicts a victim and installs `node`. A replaced entry's reference on its
// vnode is recorded in `dropped` and released by the caller AFTER g_pc_lock
// is dropped, with close-side purging suppressed because the cache operation
// already handles that reference. Bounded: an
// unflushable dirty victim (I/O error, OOM) is aged and skipped instead of
// re-selecting it forever.
static PageCacheEntry *pc_evict_and_allocate_locked(VNode *node, uint64_t page_index, uint64_t &flags, VNode **dropped,
                                                    size_t dropped_cap, size_t &dropped_count)
{
    for (uint32_t attempts = 0; attempts < MAX_CACHE_PAGES; attempts++) {
        PageCacheEntry *best_victim = nullptr;
        for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
            if (!g_page_cache[i].valid && g_page_cache[i].pin_count == 0 && !g_page_cache[i].data) {
                best_victim = &g_page_cache[i];
                break;
            }
        }

        if (!best_victim) {
            uint64_t oldest_access = -1ULL;
            for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
                // Pinned entries are in flight on another core: evicting one
                // repurposes its memory under the pin holder's memcpy.
                if (g_page_cache[i].valid && g_page_cache[i].pin_count == 0 && !pc_entry_mapped(g_page_cache[i]) &&
                    g_page_cache[i].last_access < oldest_access) {
                    oldest_access = g_page_cache[i].last_access;
                    best_victim = &g_page_cache[i];
                }
            }
        }

        if (!best_victim) {
            return nullptr;
        }

        if (best_victim->valid && best_victim->dirty) {
            if (!pc_flush_entry_unlocked(best_victim, flags)) {
                best_victim->last_access = ++g_page_cache_tick;
                continue;
            }
            continue;
        }

        if (best_victim->valid && best_victim->vnode) {
            if (dropped && dropped_count < dropped_cap)
                dropped[dropped_count++] = best_victim->vnode;
        }

        best_victim->valid = false;
        pc_release_data_locked(*best_victim);
        best_victim->vnode = node;
        best_victim->ops = node->ops;
        if (node->ops == &fat32_file_ops) {
            best_victim->path[0] = '\0';
        } else if (node->ops == &unifs_file_ops) {
            if (node->fs_data) {
                kstring::strncpy(best_victim->path, static_cast<const char *>(node->fs_data), 255);
                best_victim->path[255] = '\0';
            } else {
                best_victim->path[0] = '\0';
            }
        }
        best_victim->page_index = page_index;
        best_victim->file_size = node->size;
        best_victim->dirty = false;
        best_victim->write_generation = 0;
        best_victim->pin_count = 0;
        best_victim->last_access = ++g_page_cache_tick;

        // The cache entry holds a reference on the node until it is evicted
        // or purged; this is what keeps the node alive across flushes.
        __sync_fetch_and_add(&node->ref_count, 1);

        return best_victim;
    }
    return nullptr;
}

static void pc_mapping_ref_locked(PageCacheEntry *entry, uint64_t *mapping_phys)
{
    if (!mapping_phys)
        return;
    const uint64_t phys = pc_data_phys(*entry);
    if (phys)
        pmm_refcount_inc(reinterpret_cast<void *>(phys));
    *mapping_phys = phys;
    entry->pin_count--;
}

static PageCacheEntry *pc_get_page(VNode *node, uint64_t page_index, uint64_t *mapping_phys = nullptr)
{
    if (mapping_phys)
        *mapping_phys = 0;
    uint64_t flags = spinlock_acquire_irqsave(&g_pc_lock);
    PageCacheEntry *entry = pc_find_locked(node, page_index);
    if (entry) {
        entry->last_access = ++g_page_cache_tick;
        entry->pin_count++;
        pc_mapping_ref_locked(entry, mapping_phys);
        spinlock_release_irqrestore(&g_pc_lock, flags);
        return entry;
    }
    spinlock_release_irqrestore(&g_pc_lock, flags);

    void *temp_frame = pmm_alloc_frame();
    if (!temp_frame)
        return nullptr;
    uint8_t *temp_buf = reinterpret_cast<uint8_t *>(vmm_phys_to_virt(reinterpret_cast<uint64_t>(temp_frame)));
    kstring::zero_memory(temp_buf, 4096);

    uint64_t offset = page_index * 4096;
    if (offset < node->size) {
        uint64_t to_read = 4096;
        if (offset + to_read > node->size) {
            to_read = node->size - offset;
        }
        int64_t bytes_read = node->ops->read(node, temp_buf, to_read, offset, nullptr);
        if (bytes_read < 0) {
            pmm_free_frame(temp_frame);
            return nullptr;
        }
        if (static_cast<uint64_t>(bytes_read) < to_read) {
            kstring::zero_memory(temp_buf + bytes_read, 4096 - bytes_read);
        }
    }

    VNode *dropped[4];
    size_t dropped_count = 0;

    flags = spinlock_acquire_irqsave(&g_pc_lock);
    entry = pc_find_locked(node, page_index);
    if (entry) {
        entry->last_access = ++g_page_cache_tick;
        entry->pin_count++;
        pc_mapping_ref_locked(entry, mapping_phys);
        spinlock_release_irqrestore(&g_pc_lock, flags);
        pmm_free_frame(temp_frame);
        return entry;
    }

    entry = pc_evict_and_allocate_locked(node, page_index, flags, dropped, 4, dropped_count);
    if (!entry) {
        spinlock_release_irqrestore(&g_pc_lock, flags);
        pmm_free_frame(temp_frame);
        for (size_t i = 0; i < dropped_count; i++)
            vfs_close_vnode_impl(dropped[i], false);
        return nullptr;
    }

    // The new entry takes ownership of the freshly populated PMM frame.
    entry->data = temp_buf;
    entry->valid = true;
    entry->pin_count++;
    pc_mapping_ref_locked(entry, mapping_phys);
    spinlock_release_irqrestore(&g_pc_lock, flags);

    for (size_t i = 0; i < dropped_count; i++)
        vfs_close_vnode_impl(dropped[i], false);
    return entry;
}

static int pc_purge_vnode(VNode *node)
{
    if (!node || (node->ops != &fat32_file_ops && node->ops != &unifs_file_ops))
        return 0;

    VNode *alternate = vfs_find_open_vnode_for(node, true);

    VNode *dropped[MAX_CACHE_PAGES];
    size_t dropped_count = 0;

    uint64_t flags = spinlock_acquire_irqsave(&g_pc_lock);

    for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
        if (!g_page_cache[i].valid || !pc_match(g_page_cache[i], node))
            continue;
        if (g_page_cache[i].pin_count != 0 || pc_entry_mapped(g_page_cache[i])) {
            // Another core is mid-copy or a user mapping owns a frame
            // reference: neither invalidate nor repoint it. A later pass can
            // retire the entry after those users release it.
            continue;
        }
        if (g_page_cache[i].dirty) {
            if (!pc_flush_entry_unlocked(&g_page_cache[i], flags)) {
                // Writeback failed: keep the page dirty and pinned rather than
                // discarding data that never reached the device.
                continue;
            }
        }
        if (g_page_cache[i].valid && pc_match(g_page_cache[i], node) && g_page_cache[i].pin_count == 0) {
            VNode *cached_node = g_page_cache[i].vnode;
            if (alternate) {
                // Repoint the cache at the still-open vnode for this file;
                // the entry takes a reference on it and releases the one on
                // the closing node (deferred until after the lock drops).
                g_page_cache[i].vnode = alternate;
                alternate->size = g_page_cache[i].file_size;
                __sync_fetch_and_add(&alternate->ref_count, 1);
            } else {
                g_page_cache[i].valid = false;
                pc_release_data_locked(g_page_cache[i]);
            }
            if (cached_node && dropped_count < MAX_CACHE_PAGES)
                dropped[dropped_count++] = cached_node;
        }
    }

    // Capture the purge result before dropping cache references. Those drops
    // suppress close-side purging: this operation already handles every alias
    // and must not recurse into another large purge frame or lose EIO/EBUSY.
    int result = 0;
    for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
        if (!g_page_cache[i].valid || !pc_match(g_page_cache[i], node))
            continue;
        if (g_page_cache[i].pin_count != 0 || pc_entry_mapped(g_page_cache[i])) {
            result = -EBUSY;
            continue;
        }
        if (g_page_cache[i].dirty) {
            result = -EIO;
            break;
        }
    }
    spinlock_release_irqrestore(&g_pc_lock, flags);

    for (size_t i = 0; i < dropped_count; i++)
        vfs_close_vnode_impl(dropped[i], false);

    if (alternate)
        vfs_close_vnode_impl(alternate, false);
    return result;
}

static Mount *g_mount_list = nullptr;
static Spinlock g_mount_lock = SPINLOCK_INIT;

static Mount *vfs_find_best_mount_locked(string_view path)
{
    Mount *best_mount = nullptr;
    size_t max_len = 0;

    for (Mount *curr = g_mount_list; curr; curr = curr->next) {
        string_view m_path(curr->path);
        if (!path.starts_with(m_path))
            continue;

        size_t len = m_path.size();
        if (path.size() != len && path[len] != '/' && !(len == 1 && m_path[0] == '/'))
            continue;

        if (len >= max_len) {
            max_len = len;
            best_mount = curr;
        }
    }

    return best_mount;
}

static bool vfs_path_is_storage_guarded(const char *path)
{
    if (!path || path[0] != '/')
        return false;

    uint64_t flags = spinlock_acquire_irqsave(&g_mount_lock);
    const Mount *mount = vfs_find_best_mount_locked(string_view(path));
    bool guarded = mount && (mount->flags & VFS_MOUNT_FLAG_STORAGE_GUARDED) != 0;
    spinlock_release_irqrestore(&g_mount_lock, flags);
    return guarded;
}

void vfs_init()
{
}

// ---- Path resolution ------------------------------------------------------

int vfs_mount_ex(const char *path, VNode *root, uint32_t flags, const char *source)
{
    if (!path || !root)
        return -EINVAL;

    auto *m = static_cast<Mount *>(malloc(sizeof(Mount)));
    if (!m)
        return -ENOMEM;

    kstring::strncpy(m->path, path, 63);
    m->path[63] = '\0';
    const char *source_name = source ? source : (root->ops == &unifs_dir_ops ? "unifs" : "none");
    kstring::strncpy(m->source, source_name, sizeof(m->source) - 1);
    m->source[sizeof(m->source) - 1] = '\0';
    m->root = root;
    m->flags = flags;

    if ((flags & VFS_MOUNT_FLAG_STORAGE_GUARDED) != 0 && root->is_dir) {
        // Storage-mode guarded mounts, such as /data, already require the user
        // to switch storage into writable mode before writes are allowed. Do not
        // additionally make the mount root unwritable to regular app UIDs just
        // because the VNode default owner is root.
        root->mode = S_IFDIR | 0777;
    }

    uint64_t sl_flags = spinlock_acquire_irqsave(&g_mount_lock);
    m->next = g_mount_list;
    g_mount_list = m;
    spinlock_release_irqrestore(&g_mount_lock, sl_flags);

    KLOG(LogModule::Fs, LogLevel::Info, "vfs: mounted filesystem at %s", path);
    return 0;
}

int vfs_mount(const char *path, VNode *root)
{
    return vfs_mount_ex(path, root, 0);
}

[[nodiscard]] static VNode *vfs_resolve_path(string_view path, const char **out_rel_path)
{
    if (path.empty() || path[0] != '/')
        return nullptr;

    uint64_t flags = spinlock_acquire_irqsave(&g_mount_lock);
    const Mount *best_mount = vfs_find_best_mount_locked(path);
    spinlock_release_irqrestore(&g_mount_lock, flags);

    if (!best_mount)
        return nullptr;

    size_t max_len = kstring::strlen(best_mount->path);

    const char *rel_ptr = path.data() + max_len;
    while (*rel_ptr == '/')
        rel_ptr++;

    if (out_rel_path)
        *out_rel_path = rel_ptr;
    return best_mount->root;
}

void vfs_resolve_relative_path(const char *cwd, const char *path, char *out)
{
    // `out` holds 512 bytes: an absolute, lexically normalized path (no "."
    // or ".." components left, no duplicate slashes).
    if (!out)
        return;
    if (!path) {
        out[0] = '\0';
        return;
    }

    char temp[512];
    size_t len = 0;
    if (path[0] != '/' && cwd && cwd[0]) {
        for (; cwd[len] && len < sizeof(temp) - 1; len++)
            temp[len] = cwd[len];
        if (len == 0 || temp[len - 1] != '/') {
            if (len < sizeof(temp) - 1)
                temp[len++] = '/';
        }
    }
    for (const char *s = path; *s && len < sizeof(temp) - 1; s++)
        temp[len++] = *s;
    temp[len] = '\0';

    char *segments[128];
    size_t depth = 0;
    char *tok = temp;
    if (*tok == '/')
        tok++;
    while (*tok) {
        char *end = tok;
        while (*end && *end != '/')
            end++;
        const char saved = *end;
        *end = '\0';
        if (kstring::strcmp(tok, "..") == 0) {
            if (depth > 0)
                depth--;
        } else if (kstring::strcmp(tok, ".") != 0) {
            if (depth < sizeof(segments) / sizeof(segments[0]))
                segments[depth++] = tok;
        }
        if (saved == '\0')
            break;
        tok = end + 1;
    }

    size_t out_len = 0;
    for (size_t i = 0; i < depth; i++) {
        const size_t name_len = kstring::strlen(segments[i]);
        if (out_len + name_len + 2 >= 512)
            break; // path too long: the tail is dropped
        out[out_len++] = '/';
        kstring::memcpy(out + out_len, segments[i], name_len);
        out_len += name_len;
    }
    if (out_len == 0)
        out[out_len++] = '/';
    out[out_len] = '\0';
}

static int vfs_readlink_node(VNode *node, char *out, size_t capacity)
{
    if (!node || !out || capacity == 0 || !node->ops->readlink)
        return -EINVAL;
    out[0] = '\0';
    return node->ops->readlink(node, out, capacity);
}

[[nodiscard]] static VNode *vfs_lookup_vnode_ex_impl(const char *path, int *err, bool follow_final, unsigned int depth,
                                                     char *canonical)
{
    if (err)
        *err = 0;
    if (depth >= 8) {
        if (err)
            *err = ELOOP;
        return nullptr;
    }
    const char *rel_path = nullptr;
    VNode *root = vfs_resolve_path(string_view(path), &rel_path);
    if (!root) {
        if (err)
            *err = ENOENT;
        return nullptr;
    }

    if (*rel_path == '\0') {
        if (canonical)
            kstring::strncpy(canonical, path, 511);
        __sync_fetch_and_add(&root->ref_count, 1);
        return root;
    }

    if (!root->ops->lookup) {
        if (err)
            *err = ENOTDIR;
        return nullptr;
    }

    VNode *current = root;
    __sync_fetch_and_add(&current->ref_count, 1);

    char path_copy[512];
    kstring::strncpy(path_copy, rel_path, 511);
    path_copy[511] = '\0'; // strncpy does not terminate when the source fills n

    char *name = path_copy;
    char *next = nullptr;

    while (name) {
        next = nullptr;
        for (char *p = name; *p; p++) {
            if (*p == '/') {
                *p = '\0';
                next = p + 1;
                break;
            }
        }

        if (name[0] != '\0') {
            if (!current->is_dir || !current->ops->lookup) {
                vfs_close_vnode(current);
                if (err)
                    *err = ENOTDIR;
                return nullptr;
            }
            if (!vfs_check_permission(current, 1)) { // X permission needed for lookup
                vfs_close_vnode(current);
                if (err)
                    *err = EACCES;
                return nullptr;
            }
            VNode *next_node = current->ops->lookup(current, name);
            vfs_close_vnode(current);
            if (!next_node) {
                if (err)
                    *err = ENOENT;
                return nullptr;
            }

            const bool final_component = !next || *next == '\0';
            if ((next_node->mode & S_IFMT) == S_IFLNK && (!final_component || follow_final)) {
                char target[256];
                const int read_result = vfs_readlink_node(next_node, target, sizeof(target));
                if (read_result != 0) {
                    vfs_close_vnode(next_node);
                    if (err)
                        *err = -read_result;
                    return nullptr;
                }

                char resolved[512];
                if (target[0] == '/') {
                    kstring::strncpy(resolved, target, 511);
                    resolved[511] = '\0';
                } else {
                    char parent[512];
                    kstring::strncpy(parent, path, 511);
                    parent[511] = '\0';
                    char *slash = kstring::strrchr(parent, '/');
                    if (slash && slash != parent)
                        *slash = '\0';
                    else
                        kstring::strncpy(parent, "/", 2);
                    kstring::strncpy(resolved, parent, 511);
                    resolved[511] = '\0';
                    if (kstring::strlen(resolved) > 1)
                        kstring::strncat(resolved, "/", 511 - kstring::strlen(resolved));
                    kstring::strncat(resolved, target, 511 - kstring::strlen(resolved));
                }
                const size_t suffix = next && *next ? 1 + kstring::strlen(next) : 0;
                if (kstring::strlen(resolved) + suffix >= sizeof(resolved)) {
                    vfs_close_vnode(next_node);
                    if (err)
                        *err = ENAMETOOLONG;
                    return nullptr;
                }
                if (next && *next) {
                    kstring::strncat(resolved, "/", 511 - kstring::strlen(resolved));
                    kstring::strncat(resolved, next, 511 - kstring::strlen(resolved));
                }
                vfs_close_vnode(next_node);
                return vfs_lookup_vnode_ex_impl(resolved, err, follow_final, depth + 1, canonical);
            }
            current = next_node;
        }
        name = next;
    }

    if (canonical)
        kstring::strncpy(canonical, path, 511);
    return current;
}

[[nodiscard]] VNode *vfs_lookup_vnode_ex_flags(const char *path, int *err, bool follow_final)
{
    return vfs_lookup_vnode_ex_impl(path, err, follow_final, 0, nullptr);
}

[[nodiscard]] VNode *vfs_lookup_vnode_ex(const char *path, int *err)
{
    return vfs_lookup_vnode_ex_flags(path, err, true);
}

int vfs_realpath(const char *path, char *out)
{
    if (!path || !out)
        return -EFAULT;
    int err = 0;
    VNode *node = vfs_lookup_vnode_ex_impl(path, &err, true, 0, out);
    if (!node)
        return -err;
    out[511] = '\0';
    vfs_close_vnode(node);
    return 0;
}

[[nodiscard]] VNode *vfs_lookup_vnode(const char *path)
{
    return vfs_lookup_vnode_ex(path, nullptr);
}

void vfs_sync()
{
    // Snapshot and pin the mount roots, then run the filesystem syncs with
    // the mount lock dropped: fs syncs issue real device I/O and must not run
    // with interrupts masked.
    constexpr int MAX_SYNC_ROOTS = 16;
    VNode *roots[MAX_SYNC_ROOTS];
    int root_count = 0;

    uint64_t flags = spinlock_acquire_irqsave(&g_mount_lock);
    for (const Mount *m = g_mount_list; m && root_count < MAX_SYNC_ROOTS; m = m->next) {
        if (m->root) {
            __sync_fetch_and_add(&m->root->ref_count, 1);
            roots[root_count++] = m->root;
        }
    }
    spinlock_release_irqrestore(&g_mount_lock, flags);

    for (int i = 0; i < root_count; i++) {
        if (roots[i]->ops && roots[i]->ops->sync) {
            roots[i]->ops->sync(roots[i]);
        }
        vfs_close_vnode(roots[i]);
    }

    uint64_t pc_flags = spinlock_acquire_irqsave(&g_pc_lock);
    for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
        if (g_page_cache[i].valid && g_page_cache[i].dirty) {
            pc_flush_entry_unlocked(&g_page_cache[i], pc_flags);
        }
    }
    spinlock_release_irqrestore(&g_pc_lock, pc_flags);

    // Commit volatile write caches now that all filesystem data and metadata
    // have been handed to the devices.
    block_dev_flush_all();
}

static void vfs_close_vnode_impl(VNode *node, bool purge_cache)
{
    if (!node)
        return;

    if (__sync_sub_and_fetch(&node->ref_count, 1) == 0) {
        // No fd and no cache entry references it any more (cache entries
        // hold their own references), so it is safe to destroy.
        bool is_mount_root = false;
        uint64_t flags = spinlock_acquire_irqsave(&g_mount_lock);
        for (const Mount *m = g_mount_list; m; m = m->next) {
            if (m->root == node) {
                is_mount_root = true;
                break;
            }
        }
        spinlock_release_irqrestore(&g_mount_lock, flags);

        if (!is_mount_root) {
            if (node->ops->close)
                node->ops->close(node);
            free(node);
        }
        return;
    }

    // Last fd for this file closed while cache entries still reference it:
    // flush dirty pages to disk and drop those entries so the node can be
    // released. If another fd is still open, keep the cache warm for it.
    if (purge_cache && (node->ops == &fat32_file_ops || node->ops == &unifs_file_ops) &&
        !vfs_find_open_vnode_for(node)) {
        // Capture the backing device before the purge: dropping the cache
        // references can free the vnode itself.
        BlockDevice *dev = (node->ops == &fat32_file_ops) ? fat32_vnode_device(node) : nullptr;
        pc_purge_vnode(node);
        // The purge handed the file's data to the device's volatile write
        // cache; commit it so a saved-and-closed file survives power loss
        // without waiting for a global sync. One coalesced flush per closed
        // file replaces the old per-write flushes.
        if (dev)
            block_dev_flush(dev);
    }
}

void vfs_close_vnode(VNode *node)
{
    vfs_close_vnode_impl(node, true);
}

Mount *vfs_get_mounts()
{
    return g_mount_list;
}

static const char *vfs_mount_fs_type(const Mount *mount)
{
    if (mount->root && mount->root->ops == &unifs_dir_ops)
        return "unifs";
    if (mount->root && mount->root->ops == &fat32_dir_ops)
        return "fat32";
    if (kstring::strcmp(mount->path, "/proc") == 0)
        return "procfs";
    if (kstring::strcmp(mount->path, "/dev") == 0 || kstring::strcmp(mount->path, "/dev/pts") == 0)
        return "devfs";
    if (kstring::strcmp(mount->path, "/tmp") == 0)
        return "unixfs";
    return "unknown";
}

int vfs_get_mount_info(uint64_t index, VfsMountInfo *out)
{
    if (!out)
        return -EFAULT;
    const uint64_t flags = spinlock_acquire_irqsave(&g_mount_lock);
    Mount *mount = g_mount_list;
    while (mount && index != 0) {
        mount = mount->next;
        index--;
    }
    if (!mount) {
        spinlock_release_irqrestore(&g_mount_lock, flags);
        return -ENOENT;
    }

    kstring::zero_memory(out, sizeof(*out));
    kstring::strncpy(out->path, mount->path, sizeof(out->path) - 1);
    kstring::strncpy(out->source, mount->source, sizeof(out->source) - 1);
    kstring::strncpy(out->fs_type, vfs_mount_fs_type(mount), sizeof(out->fs_type) - 1);
    out->flags = mount->flags;
    spinlock_release_irqrestore(&g_mount_lock, flags);
    return 0;
}

// ---- VNode attributes -----------------------------------------------------

static constexpr mode_t VFS_DEFAULT_FILE_MODE = S_IFREG | 0644;
static constexpr mode_t VFS_DEFAULT_DIR_MODE = S_IFDIR | 0755;

int64_t vfs_now()
{
    return static_cast<int64_t>(wallclock_utc_epoch());
}

[[nodiscard]] bool vfs_check_permission(const VNode *node, int mask)
{
    const Process *p = process_get_current();
    if (!p)
        return true; // Kernel-level tasks often have no process struct initially
    const uint32_t mode = node->mode;
    if (p->uid == 0) {
        // Root bypasses every check except execute, which still needs one x bit.
        if (!(mask & 1))
            return true;
        return (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
    }

    // POSIX permission classes: the owner class alone decides for the owner,
    // the group class alone for group members, the other class for the rest.
    uint32_t bits = mode & 0777u;
    if (node->uid == p->uid)
        bits >>= 6;
    else if (node->gid == p->gid)
        bits >>= 3;
    bits &= 7u;
    if ((mask & 4) && !(bits & 4u))
        return false;
    if ((mask & 2) && !(bits & 2u))
        return false;
    if ((mask & 1) && !(bits & 1u))
        return false;
    return true;
}

[[nodiscard]] VNode *vfs_create_vnode(uint64_t inode_id, uint64_t size, bool is_dir, VNodeOps *ops, void *fs_data)
{
    VNode *node = static_cast<VNode *>(malloc(sizeof(VNode)));
    if (!node)
        return nullptr;

    node->inode_id = inode_id;
    node->size = size;
    node->uid = 0; // Default to root, filesystem drivers should override
    node->gid = 0;
    node->mode = is_dir ? VFS_DEFAULT_DIR_MODE : VFS_DEFAULT_FILE_MODE;
    node->is_dir = is_dir;
    node->ops = ops;
    node->fs_data = fs_data;
    node->rdev = 0;
    node->nlink = 1;
    node->atime = node->mtime = node->ctime = vfs_now();
    node->ref_count = 1;
    return node;
}

[[nodiscard]] static uint64_t vfs_node_dev(const VNode *node)
{
    // One id per filesystem so st_dev comparisons identify mount boundaries.
    if (node->ops == &fat32_file_ops || node->ops == &fat32_dir_ops)
        return 0xFD32;
    if (node->ops == &unifs_file_ops || node->ops == &unifs_dir_ops)
        return 0x1F5;
    if (node->rdev != 0)
        return 0x5; // device nodes
    return 0;
}

void vfs_fill_stat(const VNode *node, struct stat *out)
{
    kstring::zero_memory(out, sizeof(*out));
    out->st_dev = vfs_node_dev(node);
    out->st_ino = node->inode_id;
    out->st_nlink = node->nlink != 0 ? node->nlink : 1;
    out->st_mode = node->mode;
    out->st_uid = node->uid;
    out->st_gid = node->gid;
    out->st_rdev = node->rdev;
    out->st_size = static_cast<off_t>(node->size);
    out->st_blksize = 4096;
    out->st_blocks = static_cast<blkcnt_t>((node->size + 511) / 512);
    out->st_atim = {static_cast<time_t>(node->atime), 0};
    out->st_mtim = {static_cast<time_t>(node->mtime), 0};
    out->st_ctim = {static_cast<time_t>(node->ctime), 0};
}

static uint64_t g_next_device_id = 1;

[[nodiscard]] uint64_t vfs_next_device_id()
{
    return __sync_fetch_and_add(&g_next_device_id, 1);
}

static bool vfs_uses_page_cache(const VNode *node)
{
    return (node->ops == &fat32_file_ops || node->ops == &unifs_file_ops) && !node->is_dir;
}

bool vfs_mmap_supported(const VNode *node)
{
    return node && vfs_uses_page_cache(node);
}

uint64_t vfs_mmap_page(VNode *node, uint64_t file_offset)
{
    if (!vfs_mmap_supported(node) || (file_offset & 0xFFFULL) != 0 || file_offset >= node->size)
        return 0;

    uint64_t phys = 0;
    PageCacheEntry *entry = pc_get_page(node, file_offset / 4096, &phys);
    return entry ? phys : 0;
}

bool vfs_mmap_mark_dirty(VNode *node, uint64_t file_offset, uint64_t phys)
{
    if ((file_offset & 0xFFFULL) != 0)
        return false;
    const uint64_t flags = spinlock_acquire_irqsave(&g_pc_lock);
    for (size_t i = 0; i < MAX_CACHE_PAGES; i++) {
        PageCacheEntry &entry = g_page_cache[i];
        if (!entry.valid || entry.page_index != file_offset / 4096 || pc_data_phys(entry) != phys ||
            !pc_match(entry, node))
            continue;
        entry.dirty = true;
        entry.write_generation++;
        entry.last_access = ++g_page_cache_tick;
        if (entry.vnode)
            entry.vnode->mtime = entry.vnode->ctime = vfs_now();
        spinlock_release_irqrestore(&g_pc_lock, flags);
        return true;
    }
    spinlock_release_irqrestore(&g_pc_lock, flags);
    return false;
}

// Regular files, directories, memory files and block devices have a
// position; pipes, sockets and character devices stream.
static bool vfs_is_seekable(const VNode *node)
{
    const uint32_t type = node->mode & S_IFMT;
    return type == S_IFREG || type == S_IFDIR || type == S_IFBLK;
}

static bool vfs_writes_blocked(const File *file)
{
    return (file->flags & FILE_FLAG_STORAGE_GUARDED_WRITE) != 0 && !storage_writes_allowed();
}

// ---- Open file descriptions ----------------------------------------------

[[nodiscard]] File *file_create(VNode *vnode, uint32_t flags)
{
    auto *f = static_cast<File *>(malloc(sizeof(File)));
    if (!f)
        return nullptr;
    f->vnode = vnode;
    f->offset = 0;
    f->dir_pos = 0;
    f->flags = flags;
    f->refs = 1;
    return f;
}

void file_ref(File *f)
{
    if (f)
        __sync_fetch_and_add(&f->refs, 1);
}

void file_release(File *f)
{
    if (!f)
        return;
    if (__sync_sub_and_fetch(&f->refs, 1) != 0)
        return;
    VNode *node = f->vnode;
    free(f);
    if (node)
        vfs_close_vnode(node);
}

FdTable *fd_table_alloc(bool stdio)
{
    auto *t = static_cast<FdTable *>(aligned_alloc(64, sizeof(FdTable)));
    if (!t)
        return nullptr;
    kstring::zero_memory(t, sizeof(FdTable));
    spinlock_init(&t->lock);
    t->refs = 1;
    if (stdio) {
        // stdin, stdout and stderr: three separate open files over the one
        // console device, so a status flag change on one (O_NONBLOCK) leaves
        // the others alone.
        static const uint32_t stdio_access[3] = {O_RDONLY, O_WRONLY, O_WRONLY};
        for (int i = 0; i < 3; i++) {
            VNode *console = console_open_vnode();
            if (!console)
                break;
            File *f = file_create(console, stdio_access[static_cast<size_t>(i)]);
            if (!f) {
                vfs_close_vnode(console);
                break;
            }
            t->fds[i].file = f;
        }
    }
    return t;
}

FdTable *fd_table_copy(FdTable *src)
{
    if (!src)
        return nullptr;
    auto *t = fd_table_alloc(false);
    if (!t)
        return nullptr;

    // irqsave: the table lock is an IRQ-touched leaf, and a raw acquire here
    // let the resched IPI (and any future IRQ path taking it) preempt
    // mid-copy.
    uint64_t flags = spinlock_acquire_irqsave(&src->lock);
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        t->fds[i] = src->fds[i];
        if (t->fds[i].file)
            file_ref(t->fds[i].file); // fork shares the open file (and its position)
    }
    spinlock_release_irqrestore(&src->lock, flags);
    return t;
}

FdTable *fd_table_share(FdTable *t)
{
    if (!t)
        return nullptr;
    uint64_t flags = spinlock_acquire_irqsave(&t->lock);
    t->refs++;
    spinlock_release_irqrestore(&t->lock, flags);
    return t;
}

void fd_table_release(FdTable *t)
{
    if (!t)
        return;

    // Detach under the table lock and drop the file references outside of it
    // (a close can do real work through the vnode's close op).
    File *files[MAX_OPEN_FILES];
    int count = 0;
    bool final = false;

    uint64_t flags = spinlock_acquire_irqsave(&t->lock);
    if (t->refs > 0)
        t->refs--;
    final = (t->refs == 0);
    if (final) {
        for (int i = 0; i < MAX_OPEN_FILES; i++) {
            if (!t->fds[i].file)
                continue;
            if (count < MAX_OPEN_FILES)
                files[count++] = t->fds[i].file;
            t->fds[i].file = nullptr;
            t->fds[i].flags = 0;
        }
    }
    spinlock_release_irqrestore(&t->lock, flags);

    if (!final)
        return;

    for (int i = 0; i < count; i++)
        file_release(files[i]);
    aligned_free(t);
}

int fd_install_in(Process *p, File *f, int min_fd, bool cloexec)
{
    if (!p || !p->fdtab || !f)
        return -EBADF;
    if (min_fd < 0)
        min_fd = 0;

    uint64_t flags = spinlock_acquire_irqsave(&p->fdtab->lock);
    for (int i = min_fd; i < MAX_OPEN_FILES; i++) {
        if (!p->fdtab->fds[i].file) {
            p->fdtab->fds[i].file = f;
            p->fdtab->fds[i].flags = cloexec ? FD_CLOEXEC : 0u;
            file_ref(f); // under the lock: the slot is visible the moment we drop it
            spinlock_release_irqrestore(&p->fdtab->lock, flags);
            return i;
        }
    }
    spinlock_release_irqrestore(&p->fdtab->lock, flags);
    return -EMFILE;
}

int fd_install_files(File *const *files, size_t count, int min_fd, bool cloexec, int *out)
{
    Process *p = process_get_current();
    if (!p || !p->fdtab || (!files && count != 0) || (!out && count != 0))
        return -EBADF;
    if (min_fd < 0)
        min_fd = 0;
    if (count > static_cast<size_t>(MAX_OPEN_FILES - min_fd))
        return -EMFILE;

    uint64_t flags = spinlock_acquire_irqsave(&p->fdtab->lock);
    for (size_t i = 0; i < count; i++) {
        if (!files[i]) {
            spinlock_release_irqrestore(&p->fdtab->lock, flags);
            return -EBADF;
        }
    }
    size_t free_slots = 0;
    for (int i = min_fd; i < MAX_OPEN_FILES; i++)
        free_slots += p->fdtab->fds[i].file ? 0u : 1u;
    if (free_slots < count) {
        spinlock_release_irqrestore(&p->fdtab->lock, flags);
        return -EMFILE;
    }

    size_t placed = 0;
    for (int i = min_fd; placed < count && i < MAX_OPEN_FILES; i++) {
        if (p->fdtab->fds[i].file)
            continue;
        File *file = files[placed];
        p->fdtab->fds[i].file = file;
        p->fdtab->fds[i].flags = cloexec ? FD_CLOEXEC : 0u;
        file_ref(file);
        out[placed++] = i;
    }
    spinlock_release_irqrestore(&p->fdtab->lock, flags);
    return 0;
}

int fd_install(File *f, int min_fd, bool cloexec)
{
    return fd_install_in(process_get_current(), f, min_fd, cloexec);
}

[[nodiscard]] File *fd_get(int fd)
{
    Process *p = process_get_current();
    if (!p || !p->fdtab || fd < 0 || fd >= MAX_OPEN_FILES)
        return nullptr;

    uint64_t flags = spinlock_acquire_irqsave(&p->fdtab->lock);
    File *f = p->fdtab->fds[fd].file;
    file_ref(f);
    spinlock_release_irqrestore(&p->fdtab->lock, flags);
    return f;
}

int fd_dup(int oldfd, int min_fd, bool cloexec)
{
    File *f = fd_get(oldfd);
    if (!f)
        return -EBADF;
    const int new_fd = fd_install(f, min_fd, cloexec);
    file_release(f);
    return new_fd;
}

int fd_close(int fd)
{
    Process *p = process_get_current();
    if (!p || !p->fdtab || fd < 0 || fd >= MAX_OPEN_FILES)
        return -EBADF;

    File *f = nullptr;
    uint64_t flags = spinlock_acquire_irqsave(&p->fdtab->lock);
    f = p->fdtab->fds[fd].file;
    p->fdtab->fds[fd].file = nullptr;
    p->fdtab->fds[fd].flags = 0;
    spinlock_release_irqrestore(&p->fdtab->lock, flags);

    if (!f)
        return -EBADF;
    file_release(f);
    return 0;
}

void fd_close_cloexec(Process *p)
{
    if (!p || !p->fdtab)
        return;

    // Detach under the table lock and release the files outside it (a
    // close can do real work through the vnode's close op).
    File *files[MAX_OPEN_FILES];
    int count = 0;
    uint64_t flags = spinlock_acquire_irqsave(&p->fdtab->lock);
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        if (p->fdtab->fds[i].file && (p->fdtab->fds[i].flags & FD_CLOEXEC)) {
            files[count++] = p->fdtab->fds[i].file;
            p->fdtab->fds[i].file = nullptr;
            p->fdtab->fds[i].flags = 0;
        }
    }
    spinlock_release_irqrestore(&p->fdtab->lock, flags);

    for (int i = 0; i < count; i++)
        file_release(files[i]);
}

// ---- File reads and writes ------------------------------------------------

[[nodiscard]] static int64_t pc_read_file(VNode *vn, uint8_t *dest, uint64_t size, uint64_t offset)
{
    if (offset >= vn->size)
        return 0; // EOF
    uint64_t bytes_to_read = size;
    if (offset + bytes_to_read > vn->size)
        bytes_to_read = vn->size - offset;

    uint64_t total_read = 0;
    while (total_read < bytes_to_read) {
        const uint64_t curr_offset = offset + total_read;
        const uint64_t page_index = curr_offset / 4096;
        const uint64_t page_offset = curr_offset % 4096;
        uint64_t page_bytes = 4096 - page_offset;
        if (page_bytes > (bytes_to_read - total_read))
            page_bytes = bytes_to_read - total_read;

        PageCacheEntry *entry = pc_get_page(vn, page_index);
        if (!entry) {
            if (total_read > 0)
                break;
            return -EIO;
        }

        kstring::memcpy(dest + total_read, entry->data + page_offset, static_cast<size_t>(page_bytes));
        pc_unpin_page(entry);
        total_read += page_bytes;
    }
    return static_cast<int64_t>(total_read);
}

// Updates the size of every open vnode naming the same file. The walk needs
// the scheduler lock: process teardown frees fd tables out from under an
// unlocked scan.
static void vfs_sync_file_size_locked(VNode *like_node, uint64_t new_size)
{
    const uint64_t sched_flags = scheduler_big_lock_irqsave();
    Process *start = scheduler_get_process_list();
    if (start) {
        Process *curr = start;
        do {
            FdTable *table = curr->fdtab;
            if (!table) {
                curr = curr->next;
                continue;
            }
            const uint64_t fd_flags = spinlock_acquire_irqsave(&table->lock);
            for (int i = 0; i < MAX_OPEN_FILES; i++) {
                File *other_file = table->fds[i].file;
                VNode *other = other_file ? other_file->vnode : nullptr;
                if (other && other != like_node && other->ref_count > 0 && vfs_is_same_file(other, like_node)) {
                    other->size = new_size;
                }
            }
            spinlock_release_irqrestore(&table->lock, fd_flags);
            curr = curr->next;
        } while (curr != start);
    }
    scheduler_big_unlock_irqrestore(sched_flags);
    pc_note_file_size(like_node, new_size);
}

// All cached truncate entry points share the same barrier. Dirty pages are
// written back before storage changes, but a pinned page or failed writeback
// keeps the old cache identity intact and refuses the operation. Proceeding
// after a partial purge would let stale pages write into reallocated clusters.
static int vfs_prepare_truncate(VNode *node)
{
    if (!vfs_uses_page_cache(node))
        return 0;
    if (vfs_file_has_mappings(node) || vfs_find_open_vnode_for(node))
        return -EBUSY;

    return pc_purge_vnode(node);
}

static void vfs_complete_truncate(VNode *node, uint64_t size)
{
    node->size = size;
    node->mtime = node->ctime = vfs_now();
    if (vfs_uses_page_cache(node))
        vfs_sync_file_size_locked(node, size);
}

[[nodiscard]] static int64_t pc_write_file(VNode *vn, const uint8_t *src, uint64_t size, uint64_t offset)
{
    if (size == 0)
        return 0;
    uint64_t bytes_to_write = size;
    uint64_t total_written = 0;
    bool io_error = false;

    // uniFS enforces its per-file cap only at flush time; check it here so a
    // write beyond the cap fails instead of succeeding and silently
    // truncating when the page-cache flush hits the limit (the unflushable
    // page would stay dirty and pinned forever).
    if (vn->ops == &unifs_file_ops) {
        if (bytes_to_write > unifs_max_file_size() || offset > unifs_max_file_size() - bytes_to_write) {
            const uint64_t allowed = unifs_max_file_size() > offset ? unifs_max_file_size() - offset : 0;
            if (allowed == 0)
                return -ENOSPC;
            bytes_to_write = allowed;
        }
    }

    while (total_written < bytes_to_write) {
        const uint64_t curr_offset = offset + total_written;
        const uint64_t page_index = curr_offset / 4096;
        const uint64_t page_offset = curr_offset % 4096;
        uint64_t page_bytes = 4096 - page_offset;
        if (page_bytes > (bytes_to_write - total_written))
            page_bytes = bytes_to_write - total_written;

        PageCacheEntry *entry = pc_get_page(vn, page_index);
        if (!entry) {
            io_error = true;
            break;
        }

        // Copy + dirty-mark under the cache lock, with the entry pinned
        // (pc_get_page pinned it): no eviction can repurpose the slot
        // between the copy and the mark, and concurrent readers on other
        // cores see whole pages.
        {
            uint64_t pc_flags = spinlock_acquire_irqsave(&g_pc_lock);
            kstring::memcpy(entry->data + page_offset, src + total_written, static_cast<size_t>(page_bytes));
            entry->dirty = true;
            entry->write_generation++;
            entry->last_access = ++g_page_cache_tick;
            spinlock_release_irqrestore(&g_pc_lock, pc_flags);
        }
        pc_unpin_page(entry);

        total_written += page_bytes;
    }

    if (total_written == 0 && io_error)
        return -EIO;

    if (offset + total_written > vn->size) {
        vn->size = offset + total_written;
        vfs_sync_file_size_locked(vn, vn->size);
    }
    vn->mtime = vn->ctime = vfs_now();
    return static_cast<int64_t>(total_written);
}

int64_t vfs_file_read(File *file, void *buf, uint64_t size)
{
    VNode *vn = file->vnode;
    if (!vn)
        return -EBADF;
    if ((file->flags & O_ACCMODE) == O_WRONLY)
        return -EBADF;
    if (vn->is_dir)
        return -EISDIR;
    if ((file->flags & FILE_FLAG_STORAGE_GUARDED) != 0 && !storage_reads_allowed())
        return -EACCES;

    int64_t res;
    if (vfs_uses_page_cache(vn)) {
        res = pc_read_file(vn, static_cast<uint8_t *>(buf), size, file->offset);
        if (res > 0)
            __sync_fetch_and_add(&file->offset, static_cast<uint64_t>(res));
    } else {
        if (!vn->ops->read)
            return -EINVAL;
        res = vn->ops->read(vn, buf, size, file->offset, file);
        if (res > 0 && vfs_is_seekable(vn))
            __sync_fetch_and_add(&file->offset, static_cast<uint64_t>(res));
    }
    return res;
}

int64_t vfs_file_write(File *file, const void *buf, uint64_t size)
{
    VNode *vn = file->vnode;
    if (!vn)
        return -EBADF;
    if ((file->flags & O_ACCMODE) == O_RDONLY)
        return -EBADF;
    if (vfs_writes_blocked(file))
        return -EACCES;

    // O_APPEND anchors every write at the current end of the file.
    const uint64_t offset = (file->flags & O_APPEND) ? vn->size : file->offset;
    int64_t res;
    if (vfs_uses_page_cache(vn)) {
        res = pc_write_file(vn, static_cast<const uint8_t *>(buf), size, offset);
        if (res >= 0)
            __sync_fetch_and_add(&file->offset, static_cast<uint64_t>(res));
    } else {
        if (!vn->ops->write)
            return -EINVAL;
        res = vn->ops->write(vn, buf, size, offset, file);
        if (res > 0 && vfs_is_seekable(vn))
            __sync_fetch_and_add(&file->offset, static_cast<uint64_t>(res));
    }
    return res;
}

int64_t vfs_file_pread(File *file, void *buf, uint64_t size, int64_t offset)
{
    VNode *vn = file->vnode;
    if (!vn)
        return -EBADF;
    if ((file->flags & O_ACCMODE) == O_WRONLY)
        return -EBADF;
    if (offset < 0)
        return -EINVAL;
    if (vn->is_dir)
        return -EISDIR;
    if ((file->flags & FILE_FLAG_STORAGE_GUARDED) != 0 && !storage_reads_allowed())
        return -EACCES;
    if (vfs_uses_page_cache(vn))
        return pc_read_file(vn, static_cast<uint8_t *>(buf), size, static_cast<uint64_t>(offset));
    return vn->ops->read(vn, buf, size, static_cast<uint64_t>(offset), file);
}

int64_t vfs_file_pwrite(File *file, const void *buf, uint64_t size, int64_t offset)
{
    VNode *vn = file->vnode;
    if (!vn)
        return -EBADF;
    if ((file->flags & O_ACCMODE) == O_RDONLY)
        return -EBADF;
    if (offset < 0)
        return -EINVAL;
    if (vfs_writes_blocked(file))
        return -EACCES;
    if (vfs_uses_page_cache(vn))
        return pc_write_file(vn, static_cast<const uint8_t *>(buf), size, static_cast<uint64_t>(offset));
    return vn->ops->write(vn, buf, size, static_cast<uint64_t>(offset), file);
}

int64_t vfs_file_seek(File *file, int64_t offset, int whence)
{
    VNode *vn = file->vnode;
    if (!vn)
        return -EBADF;

    if (vn->is_dir) {
        // A directory stream only supports rewinding (or repositioning) the
        // cursor; the position is the entry index.
        if (whence != SEEK_SET || offset < 0)
            return -EINVAL;
        file->dir_pos = static_cast<uint64_t>(offset);
        return offset;
    }

    if (!vfs_is_seekable(vn))
        return -ESPIPE;

    int64_t base = 0;
    switch (whence) {
        case SEEK_SET:
            base = 0;
            break;
        case SEEK_CUR:
            base = static_cast<int64_t>(file->offset);
            break;
        case SEEK_END:
            base = static_cast<int64_t>(vn->size);
            break;
        default:
            return -EINVAL;
    }

    int64_t pos = 0;
    if (__builtin_add_overflow(base, offset, &pos))
        return -EOVERFLOW;
    if (pos < 0)
        return -EINVAL;
    file->offset = static_cast<uint64_t>(pos);
    return pos;
}

int64_t vfs_file_truncate(File *file, uint64_t size)
{
    VNode *vn = file->vnode;
    if (!vn)
        return -EBADF;
    if ((file->flags & O_ACCMODE) == O_RDONLY)
        return -EINVAL; // not open for writing
    if (vfs_writes_blocked(file))
        return -EACCES;
    if (!vn->ops->truncate)
        return vn->is_dir ? -EISDIR : -EPERM;

    // Cached pages describe the old layout: flush them and drop them before
    // the filesystem frees or extends the backing storage. Another open
    // descriptor would keep mapping that old layout, so refuse while one
    // exists (the caller's own descriptor is the only one allowed).
    const int prepare_res = vfs_prepare_truncate(vn);
    if (prepare_res != 0)
        return prepare_res;

    const int res = vn->ops->truncate(vn, size);
    if (res != 0)
        return res;
    vfs_complete_truncate(vn, size);
    if (file->offset > size)
        file->offset = size;
    return 0;
}

int vfs_file_getdents(File *file, void *buf, size_t size)
{
    VNode *vn = file->vnode;
    if (!vn)
        return -EBADF;
    if (!vn->is_dir || !vn->ops->getdent)
        return -ENOTDIR;
    if (size < sizeof(struct dirent))
        return -EINVAL;

    auto *out_bytes = static_cast<uint8_t *>(buf);
    size_t filled = 0;
    VfsDirent ent;
    while (filled + sizeof(struct dirent) <= size) {
        const int r = vn->ops->getdent(vn, file->dir_pos, &ent);
        if (r == -ENOENT)
            break;
        if (r < 0) {
            if (filled == 0)
                return r;
            break;
        }

        const size_t name_len = kstring::strlen(ent.name) + 1;
        size_t rec_len = offsetof(struct dirent, d_name) + name_len;
        rec_len = (rec_len + 7) & ~static_cast<size_t>(7); // records are 8-byte aligned
        if (filled + rec_len > size)
            break;

        auto *out = reinterpret_cast<struct dirent *>(out_bytes + filled);
        kstring::zero_memory(out, rec_len);
        out->d_ino = ent.ino;
        out->d_off = static_cast<off_t>(file->dir_pos + 1);
        out->d_reclen = static_cast<unsigned short>(rec_len);
        out->d_type = ent.type;
        kstring::memcpy(out->d_name, ent.name, name_len);
        filled += rec_len;
        file->dir_pos++;
    }
    return static_cast<int64_t>(filled);
}

int vfs_file_poll(File *file, uint32_t events, uint32_t *revents)
{
    VNode *vn = file->vnode;
    if (!vn)
        return -EBADF;

    // Only the directions the file was opened for can ever be ready; hangup
    // and error conditions are reported whatever the caller subscribed to.
    uint32_t wanted = events | EPOLLERR | EPOLLHUP;
    if ((file->flags & O_ACCMODE) == O_WRONLY)
        wanted &= ~EPOLLIN;
    if ((file->flags & O_ACCMODE) == O_RDONLY)
        wanted &= ~EPOLLOUT;

    if (!vn->ops->poll) {
        *revents = wanted & (EPOLLIN | EPOLLOUT); // regular files are always ready
        return 0;
    }
    return vn->ops->poll(vn, file, wanted, revents);
}

// ---- fd-based operations on the current process --------------------------

int vfs_close(int fd)
{
    return fd_close(fd);
}

int64_t vfs_read(int fd, void *buf, uint64_t size)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    const int64_t res = vfs_file_read(file, buf, size);
    file_release(file);
    return res;
}

int64_t vfs_write(int fd, const void *buf, uint64_t size)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    const int64_t res = vfs_file_write(file, buf, size);
    file_release(file);
    return res;
}

int64_t vfs_seek(int fd, int64_t offset, int whence)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    const int64_t res = vfs_file_seek(file, offset, whence);
    file_release(file);
    return res;
}

int vfs_fstat(int fd, struct stat *out)
{
    if (!out)
        return -EFAULT;
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    vfs_fill_stat(file->vnode, out);
    file_release(file);
    return 0;
}

// ---- Path operations ------------------------------------------------------

// Resolve the current task's cwd against a possibly relative path into a
// 512-byte absolute path buffer.
static void vfs_resolve(const char *path, char *resolved)
{
    Process *p = process_get_current();
    char cwd[256];
    cwd[0] = '/';
    cwd[1] = '\0';
    if (p) {
        const uint64_t flags = spinlock_acquire_irqsave(&p->cwd_lock);
        kstring::memcpy(cwd, p->cwd, sizeof(cwd));
        cwd[sizeof(cwd) - 1] = '\0';
        spinlock_release_irqrestore(&p->cwd_lock, flags);
    }
    vfs_resolve_relative_path(cwd, path, resolved);
}

// Split an absolute path (in place) into its parent directory and final
// component. `lookup` is the parent path ("/" for a top-level entry), `name`
// points into `path_copy`.
static int vfs_split_parent(char *path_copy, const char **lookup, const char **name)
{
    char *last_slash = kstring::strrchr(path_copy, '/');
    if (!last_slash)
        return -ENOTDIR; // inputs are resolved, so this is a malformed path
    const char *component = last_slash + 1;
    if (*component == '\0')
        return -ENOENT;
    if (kstring::strlen(component) > 255)
        return -ENAMETOOLONG;
    *name = component;
    if (last_slash == path_copy) {
        *lookup = "/";
    } else {
        *last_slash = '\0';
        *lookup = path_copy;
    }
    return 0;
}

// Create `name` in the parent directory of `path` (a file or a directory).
// On success the new entry carries the caller's ownership and `mode`
// filtered by the umask; *out is a referenced vnode for it.
static int vfs_create_entry(const char *path, mode_t mode, bool dir, VNode **out)
{
    char resolved[512];
    vfs_resolve(path, resolved);

    // A file and a directory may not share one visible name, regardless of
    // the backend's internal spelling for directory entries.
    int lookup_error = 0;
    VNode *existing = vfs_lookup_vnode_ex(resolved, &lookup_error);
    if (existing) {
        vfs_close_vnode(existing);
        return -EEXIST;
    }
    if (lookup_error != ENOENT)
        return -lookup_error;

    char parent_path[512];
    kstring::strncpy(parent_path, resolved, 511);
    parent_path[511] = '\0';

    const char *lookup_path = nullptr;
    const char *name = nullptr;
    int err = vfs_split_parent(parent_path, &lookup_path, &name);
    if (err)
        return err;

    VNode *parent = vfs_lookup_vnode_ex(lookup_path, &err);
    if (!parent)
        return -err;

    Process *p = process_get_current();
    const mode_t permissions = mode & 07777u & ~(p ? p->umask : 0);
    err = -ENOTDIR;
    if (parent->is_dir) {
        err = -EACCES;
        if (vfs_check_permission(parent, 2)) { // W permission needed for create
            err = dir ? (parent->ops->mkdir ? parent->ops->mkdir(parent, name, permissions) : -EPERM)
                      : (parent->ops->create ? parent->ops->create(parent, name) : -EPERM);
        }
    }
    if (err) {
        vfs_close_vnode(parent);
        return err;
    }

    VNode *node = parent->ops->lookup ? parent->ops->lookup(parent, name) : nullptr;
    vfs_close_vnode(parent);
    if (!node)
        return -EIO;

    if (p) {
        node->uid = p->uid;
        node->gid = p->gid;
    }
    node->mode = (dir ? S_IFDIR : S_IFREG) | permissions;
    *out = node; // referenced
    return 0;
}

int vfs_open(const char *path, int flags, mode_t mode)
{
    if (!path)
        return -EFAULT;
    const int access = flags & O_ACCMODE;
    const bool write_like = access != O_RDONLY;

    char resolved[512];
    vfs_resolve(path, resolved);

    const bool guarded = vfs_path_is_storage_guarded(resolved);
    if (guarded && !storage_reads_allowed())
        return -EACCES;

    int err = 0;
    bool created = false;
    VNode *node = vfs_lookup_vnode_ex_flags(resolved, &err, (flags & O_NOFOLLOW) == 0);
    if (!node && (flags & O_CREAT)) {
        // Only a missing final component may be created; a permission or
        // not-a-directory failure on the walk is reported as is.
        if (err != ENOENT)
            return -err;
        err = vfs_create_entry(resolved, mode, false, &node);
        if (err)
            return err;
        created = true;
    }
    if (!node)
        return -err;
    if ((node->mode & S_IFMT) == S_IFLNK) {
        vfs_close_vnode(node);
        return -ELOOP;
    }
    if (!created)
        pc_adopt_file_size(node);

    int result = 0;
    if (!created && (flags & O_CREAT) && (flags & O_EXCL)) {
        result = -EEXIST;
    } else if ((node->mode & S_IFMT) == S_IFSOCK) {
        result = -ENXIO;
    } else if (!vfs_check_permission(node, (access == O_RDONLY) ? 4 : (access == O_WRONLY ? 2 : 6))) {
        result = -EACCES;
    } else if (node->is_dir && write_like) {
        result = -EISDIR;
    } else if ((flags & O_DIRECTORY) && !node->is_dir) {
        result = -ENOTDIR;
    } else if ((flags & O_TRUNC) && write_like && node->size != 0) {
        // Truncating a file another fd still reads/writes frees its storage
        // under that fd. This runs before the new fd is installed, so a file
        // only open by the caller's other fds is still caught.
        if (!node->ops->truncate) {
            result = -EPERM;
        } else {
            result = vfs_prepare_truncate(node);
            if (result == 0) {
                result = node->ops->truncate(node, 0);
                if (result == 0)
                    vfs_complete_truncate(node, 0);
            }
        }
    }
    if (result != 0) {
        vfs_close_vnode(node);
        return result;
    }

    uint32_t file_flags = static_cast<uint32_t>(flags & (O_ACCMODE | O_APPEND | O_NONBLOCK));
    if (guarded) {
        file_flags |= FILE_FLAG_STORAGE_GUARDED;
        if (write_like)
            file_flags |= FILE_FLAG_STORAGE_GUARDED_WRITE;
    }

    File *file = file_create(node, file_flags); // takes over the node reference
    if (!file) {
        vfs_close_vnode(node);
        return -ENOMEM;
    }
    if (flags & O_APPEND)
        file->offset = node->size;

    const int fd = fd_install(file, 0, (flags & O_CLOEXEC) != 0);
    file_release(file);
    return fd;
}

static int vfs_stat_common(const char *path, struct stat *out, bool follow_final)
{
    if (!out)
        return -EFAULT;
    char resolved[512];
    vfs_resolve(path, resolved);
    if (vfs_path_is_storage_guarded(resolved) && !storage_reads_allowed())
        return -EACCES;

    int err = 0;
    VNode *node = vfs_lookup_vnode_ex_flags(resolved, &err, follow_final);
    if (!node)
        return -err;
    pc_adopt_file_size(node);

    vfs_fill_stat(node, out);
    node->atime = vfs_now();
    vfs_close_vnode(node);
    return 0;
}

int vfs_stat(const char *path, struct stat *out)
{
    return vfs_stat_common(path, out, true);
}

int vfs_lstat(const char *path, struct stat *out)
{
    return vfs_stat_common(path, out, false);
}

int vfs_statfs(const char *path, struct statfs *out)
{
    if (!path || !out)
        return -EFAULT;
    char resolved[512];
    vfs_resolve(path, resolved);
    int err = 0;
    VNode *target = vfs_lookup_vnode_ex(resolved, &err);
    if (!target)
        return -err;
    vfs_close_vnode(target);

    const uint64_t flags = spinlock_acquire_irqsave(&g_mount_lock);
    const Mount *mount = vfs_find_best_mount_locked(string_view(resolved));
    spinlock_release_irqrestore(&g_mount_lock, flags);
    if (!mount)
        return -ENODEV;

    kstring::zero_memory(out, sizeof(*out));
    out->f_bsize = out->f_frsize = 4096;
    out->f_namelen = 255;
    if (mount->root->ops == &fat32_dir_ops) {
        out->f_type = STATFS_FAT_MAGIC;
        return fat32_statfs(mount->root, out);
    }
    if (mount->root->ops == &unifs_dir_ops)
        out->f_type = STATFS_UNIFS_MAGIC;
    return 0;
}

int vfs_mkdir(const char *path, mode_t mode)
{
    char resolved[512];
    vfs_resolve(path, resolved);
    if (resolved[0] == '\0' || kstring::strcmp(resolved, "/") == 0)
        return -EEXIST;
    if (vfs_path_is_storage_guarded(resolved) && !storage_writes_allowed())
        return -EROFS;

    VNode *node = nullptr;
    const int err = vfs_create_entry(resolved, mode, true, &node);
    if (node)
        vfs_close_vnode(node);
    return err;
}

int vfs_create_socket(const char *path, mode_t mode, void *socket)
{
    if (!path || !socket)
        return -EINVAL;

    char resolved[512];
    vfs_resolve(path, resolved);
    char parent_path[512];
    kstring::strncpy(parent_path, resolved, 511);
    parent_path[511] = '\0';

    const char *lookup_path = nullptr;
    const char *name = nullptr;
    int err = vfs_split_parent(parent_path, &lookup_path, &name);
    if (err)
        return err;

    VNode *parent = vfs_lookup_vnode_ex(lookup_path, &err);
    if (!parent)
        return -err;
    if (!parent->is_dir) {
        vfs_close_vnode(parent);
        return -ENOTDIR;
    }
    if (!vfs_check_permission(parent, 3)) {
        vfs_close_vnode(parent);
        return -EACCES;
    }

    VNode *node = parent->ops->lookup ? parent->ops->lookup(parent, name) : nullptr;
    if (node) {
        vfs_close_vnode(node);
        vfs_close_vnode(parent);
        return -EADDRINUSE;
    }
    if (!parent->ops->create_socket) {
        vfs_close_vnode(parent);
        return -EOPNOTSUPP;
    }

    err = parent->ops->create_socket(parent, name, socket);
    if (err == 0) {
        node = parent->ops->lookup ? parent->ops->lookup(parent, name) : nullptr;
        if (!node) {
            if (parent->ops->unlink)
                parent->ops->unlink(parent, name);
            err = -EIO;
        }
    }
    if (err != 0) {
        vfs_close_vnode(parent);
        return err;
    }

    Process *p = process_get_current();
    mode_t permissions = mode & 07777u;
    if (p) {
        node->uid = p->uid;
        node->gid = p->gid;
        permissions &= ~p->umask;
    }
    node->mode = S_IFSOCK | permissions;
    vfs_close_vnode(node);
    vfs_close_vnode(parent);
    return 0;
}

int vfs_unlink(const char *path)
{
    if (!path || path[0] == '\0')
        return -ENOENT;
    char resolved[512];
    vfs_resolve(path, resolved);
    if (resolved[0] == '\0' || kstring::strcmp(resolved, "/") == 0)
        return -EBUSY;
    if (vfs_path_is_storage_guarded(resolved) && !storage_writes_allowed())
        return -EROFS;

    int err = 0;
    VNode *target = vfs_lookup_vnode_ex_flags(resolved, &err, false);
    if (!target)
        return -err;
    const bool is_dir = target->is_dir;
    const bool is_socket = (target->mode & S_IFMT) == S_IFSOCK;
    vfs_close_vnode(target);
    if (is_dir)
        return -EISDIR;

    // Refuse to delete a file that is still open: the filesystems would free
    // its clusters while dirty cache pages (or the open fd) keep writing to
    // them, corrupting whatever gets those clusters next. Socket descriptors
    // own distinct vnodes, so unlinking a socket name is safe while it listens.
    if (!is_socket && is_file_open(resolved))
        return -EBUSY;

    char parent_path[512];
    kstring::strncpy(parent_path, resolved, 511);
    parent_path[511] = '\0';
    const char *lookup_path = nullptr;
    const char *name = nullptr;
    err = vfs_split_parent(parent_path, &lookup_path, &name);
    if (err)
        return err;

    VNode *parent = vfs_lookup_vnode_ex(lookup_path, &err);
    if (!parent)
        return -err;

    int res = -ENOTDIR;
    if (parent->is_dir) {
        res = -EACCES;
        if (vfs_check_permission(parent, 2)) { // W permission needed
            if (parent->ops->unlink) {
                const int backend = parent->ops->unlink(parent, name);
                res = backend == -1 ? -EIO : backend;
            } else {
                res = -EPERM;
            }
        }
    }
    vfs_close_vnode(parent);
    return res;
}

int vfs_rmdir(const char *path)
{
    if (!path || path[0] == '\0')
        return -ENOENT;
    char resolved[512];
    vfs_resolve(path, resolved);
    if (resolved[0] == '\0' || kstring::strcmp(resolved, "/") == 0)
        return -EBUSY;
    if (vfs_path_is_storage_guarded(resolved) && !storage_writes_allowed())
        return -EROFS;

    int err = 0;
    VNode *target = vfs_lookup_vnode_ex_flags(resolved, &err, false);
    if (!target)
        return -err;

    int res = 0;
    if (!target->is_dir) {
        res = -ENOTDIR;
    } else if (is_file_open(resolved)) {
        // An open directory stream holds the entry's storage.
        res = -EBUSY;
    } else if (target->ops->getdent) {
        VfsDirent ent;
        for (uint64_t i = 0; target->ops->getdent(target, i, &ent) == 0; i++) {
            if (kstring::strcmp(ent.name, ".") != 0 && kstring::strcmp(ent.name, "..") != 0) {
                res = -ENOTEMPTY;
                break;
            }
        }
    }
    vfs_close_vnode(target);
    if (res)
        return res;

    char parent_path[512];
    kstring::strncpy(parent_path, resolved, 511);
    parent_path[511] = '\0';
    const char *lookup_path = nullptr;
    const char *name = nullptr;
    err = vfs_split_parent(parent_path, &lookup_path, &name);
    if (err)
        return err;

    VNode *parent = vfs_lookup_vnode_ex(lookup_path, &err);
    if (!parent)
        return -err;

    res = -ENOTDIR;
    if (parent->is_dir) {
        res = -EACCES;
        if (vfs_check_permission(parent, 2) && parent->ops->unlink) {
            const int backend = parent->ops->unlink(parent, name);
            res = backend == -1 ? -EIO : backend;
        }
    }
    vfs_close_vnode(parent);
    return res;
}

int vfs_rename(const char *oldpath, const char *newpath)
{
    if (!oldpath || !newpath)
        return -EFAULT;
    char resolved_old[512];
    char resolved_new[512];
    vfs_resolve(oldpath, resolved_old);
    vfs_resolve(newpath, resolved_new);
    if ((vfs_path_is_storage_guarded(resolved_old) || vfs_path_is_storage_guarded(resolved_new)) &&
        !storage_writes_allowed())
        return -EROFS;

    int err = 0;
    VNode *src = vfs_lookup_vnode_ex_flags(resolved_old, &err, false);
    if (!src)
        return -err;
    vfs_close_vnode(src);

    // Renaming an open file rewrites its directory entry slot: the open fd's
    // cached entry index would then mutate whatever entry reuses the slot
    // (on FAT32, silently corrupting an unrelated file's size/first cluster).
    // Refuse while open, exactly like unlink does.
    if (is_file_open(resolved_old))
        return -EBUSY;

    const char *old_lookup = nullptr;
    const char *new_lookup = nullptr;
    const char *old_name = nullptr;
    const char *new_name = nullptr;
    err = vfs_split_parent(resolved_old, &old_lookup, &old_name);
    if (err)
        return err;
    err = vfs_split_parent(resolved_new, &new_lookup, &new_name);
    if (err)
        return err;

    VNode *old_parent = vfs_lookup_vnode_ex(old_lookup, &err);
    if (!old_parent)
        return -err;
    VNode *new_parent = vfs_lookup_vnode_ex(new_lookup, &err);
    if (!new_parent) {
        vfs_close_vnode(old_parent);
        return -err;
    }

    int res = -EXDEV;
    if (old_parent->ops == new_parent->ops) {
        res = -ENOTDIR;
        if (old_parent->is_dir && new_parent->is_dir) {
            res = -EACCES;
            if (vfs_check_permission(old_parent, 2) && vfs_check_permission(new_parent, 2)) {
                if (old_parent->ops->rename) {
                    const int backend = old_parent->ops->rename(old_parent, old_name, new_parent, new_name);
                    res = backend == -1 ? -EIO : backend;
                } else {
                    res = -EIO;
                }
            }
        }
    }

    vfs_close_vnode(old_parent);
    vfs_close_vnode(new_parent);
    return res;
}

int vfs_link(const char *oldpath, const char *newpath)
{
    if (!oldpath || !newpath)
        return -EFAULT;
    char old_resolved[512];
    char new_resolved[512];
    vfs_resolve(oldpath, old_resolved);
    vfs_resolve(newpath, new_resolved);
    if ((vfs_path_is_storage_guarded(old_resolved) || vfs_path_is_storage_guarded(new_resolved)) &&
        !storage_writes_allowed())
        return -EROFS;

    int err = 0;
    VNode *source = vfs_lookup_vnode_ex(old_resolved, &err);
    if (!source)
        return -err;
    if (source->is_dir) {
        vfs_close_vnode(source);
        return -EPERM;
    }
    vfs_close_vnode(source);

    char old_parent_path[512];
    char new_parent_path[512];
    kstring::strncpy(old_parent_path, old_resolved, 511);
    kstring::strncpy(new_parent_path, new_resolved, 511);
    old_parent_path[511] = new_parent_path[511] = '\0';
    const char *old_lookup = nullptr;
    const char *new_lookup = nullptr;
    const char *old_name = nullptr;
    const char *new_name = nullptr;
    err = vfs_split_parent(old_parent_path, &old_lookup, &old_name);
    if (err)
        return err;
    err = vfs_split_parent(new_parent_path, &new_lookup, &new_name);
    if (err)
        return err;

    VNode *old_parent = vfs_lookup_vnode_ex(old_lookup, &err);
    if (!old_parent)
        return -err;
    VNode *new_parent = vfs_lookup_vnode_ex(new_lookup, &err);
    if (!new_parent) {
        vfs_close_vnode(old_parent);
        return -err;
    }
    int result = -EXDEV;
    if (!old_parent->is_dir || !new_parent->is_dir) {
        result = -ENOTDIR;
    } else if (old_parent->ops == new_parent->ops) {
        if (old_parent->ops->link)
            result = old_parent->ops->link(old_parent, old_name, new_parent, new_name);
        else
            result = -EOPNOTSUPP;
    }
    vfs_close_vnode(old_parent);
    vfs_close_vnode(new_parent);
    return result;
}

int vfs_symlink(const char *target, const char *linkpath)
{
    if (!target || !linkpath || target[0] == '\0')
        return -ENOENT;
    char resolved[512];
    vfs_resolve(linkpath, resolved);
    if (vfs_path_is_storage_guarded(resolved) && !storage_writes_allowed())
        return -EROFS;
    char parent_path[512];
    kstring::strncpy(parent_path, resolved, 511);
    parent_path[511] = '\0';
    const char *lookup = nullptr;
    const char *name = nullptr;
    const int err = vfs_split_parent(parent_path, &lookup, &name);
    if (err)
        return err;

    int lookup_error = 0;
    VNode *parent = vfs_lookup_vnode_ex(lookup, &lookup_error);
    if (!parent)
        return -lookup_error;
    const int result =
        !parent->is_dir ? -ENOTDIR : (parent->ops->symlink ? parent->ops->symlink(parent, name, target) : -EOPNOTSUPP);
    vfs_close_vnode(parent);
    return result;
}

int vfs_readlink(const char *path, char *out, size_t capacity)
{
    if (!path || !out || capacity == 0)
        return -EFAULT;
    char resolved[512];
    vfs_resolve(path, resolved);
    int err = 0;
    VNode *node = vfs_lookup_vnode_ex_flags(resolved, &err, false);
    if (!node)
        return -err;
    const int result = vfs_readlink_node(node, out, capacity);
    vfs_close_vnode(node);
    return result;
}

// ---- stored attributes ------------------------------------------------------

// Sends an attribute change to the node's filesystem. The filesystem updates
// the node when it succeeds; the change time is the VFS's to keep.
static int vfs_setattr(VNode *node, const VfsAttrs *attrs, uint32_t mask)
{
    if (!node->ops || !node->ops->setattr)
        return -EPERM;
    const int result = node->ops->setattr(node, attrs, mask);
    if (result == 0)
        node->ctime = vfs_now();
    return result;
}

// Root, a kernel task, or the owner of the file: the permission model knows
// one owner and no groups.
static bool vfs_caller_owns(const VNode *node)
{
    const Process *p = process_get_current();
    return !p || p->uid == 0 || p->uid == node->uid;
}

static int vfs_chmod_node(VNode *node, mode_t mode)
{
    if (!vfs_caller_owns(node))
        return -EPERM;
    const VfsAttrs attrs = {static_cast<uint32_t>(mode) & 07777u, 0, 0};
    return vfs_setattr(node, &attrs, VFS_ATTR_MODE);
}

int vfs_chmod(const char *path, mode_t mode)
{
    char resolved[512];
    vfs_resolve(path, resolved);
    int err = 0;
    VNode *node = vfs_lookup_vnode_ex(resolved, &err);
    if (!node)
        return -err;
    const int res = vfs_chmod_node(node, mode);
    vfs_close_vnode(node);
    return res;
}

int vfs_fchmod(int fd, mode_t mode)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    const int res = file->vnode ? vfs_chmod_node(file->vnode, mode) : -EBADF;
    file_release(file);
    return res;
}

// No filesystem stores an owner, and the permission model has one owner, so
// only the owner every file already has can be set.
static int vfs_chown_node(VNode *node, uid_t uid, gid_t gid)
{
    const Process *p = process_get_current();
    if (p && p->uid != 0)
        return -EPERM;
    if ((uid != static_cast<uid_t>(-1) && uid != node->uid) || (gid != static_cast<gid_t>(-1) && gid != node->gid))
        return -EPERM;
    node->ctime = vfs_now();
    return 0;
}

int vfs_chown(const char *path, uid_t uid, gid_t gid)
{
    char resolved[512];
    vfs_resolve(path, resolved);
    int err = 0;
    VNode *node = vfs_lookup_vnode_ex(resolved, &err);
    if (!node)
        return -err;
    const int res = vfs_chown_node(node, uid, gid);
    vfs_close_vnode(node);
    return res;
}

int vfs_fchown(int fd, uid_t uid, gid_t gid)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    const int res = file->vnode ? vfs_chown_node(file->vnode, uid, gid) : -EBADF;
    file_release(file);
    return res;
}

int vfs_access(const char *path, int mode)
{
    if (mode == F_OK)
        mode = 0;
    char resolved[512];
    vfs_resolve(path, resolved);
    int err = 0;
    VNode *node = vfs_lookup_vnode_ex(resolved, &err);
    if (!node)
        return -err;

    const bool ok = vfs_check_permission(node, mode);
    vfs_close_vnode(node);
    return ok ? 0 : -EACCES;
}

int vfs_truncate(const char *path, uint64_t length)
{
    char resolved[512];
    vfs_resolve(path, resolved);
    int err = 0;
    VNode *node = vfs_lookup_vnode_ex(resolved, &err);
    if (!node)
        return -err;

    int res = -EISDIR;
    if (!node->is_dir) {
        res = -EACCES;
        if (vfs_check_permission(node, 2)) {
            if (!node->ops->truncate) {
                res = -EPERM;
            } else {
                res = vfs_prepare_truncate(node);
                if (res == 0) {
                    res = node->ops->truncate(node, length);
                    if (res == 0)
                        vfs_complete_truncate(node, length);
                }
            }
        }
    }
    vfs_close_vnode(node);
    return res;
}

// A time request is valid when each given nanosecond field is in range or
// is UTIME_NOW or UTIME_OMIT.
static bool vfs_times_valid(const struct timespec *times)
{
    for (int i = 0; i < 2; i++) {
        const long nsec = times[i].tv_nsec;
        if (nsec != UTIME_NOW && nsec != UTIME_OMIT && (nsec < 0 || nsec >= 1000000000L))
            return false;
    }
    return true;
}

// The owner may set any time. Anyone else may only set both times to the
// current time, and only on a file that is writable for them.
static int vfs_set_times(VNode *node, const struct timespec *times)
{
    if (times && !vfs_times_valid(times))
        return -EINVAL;

    const int64_t now = vfs_now();
    VfsAttrs attrs = {0, 0, 0};
    uint32_t mask = 0;
    bool only_now = true;
    if (!times) {
        attrs.atime = attrs.mtime = now;
        mask = VFS_ATTR_ATIME | VFS_ATTR_MTIME;
    } else {
        if (times[0].tv_nsec != UTIME_OMIT) {
            mask |= VFS_ATTR_ATIME;
            attrs.atime = times[0].tv_nsec == UTIME_NOW ? now : times[0].tv_sec;
            only_now = only_now && times[0].tv_nsec == UTIME_NOW;
        }
        if (times[1].tv_nsec != UTIME_OMIT) {
            mask |= VFS_ATTR_MTIME;
            attrs.mtime = times[1].tv_nsec == UTIME_NOW ? now : times[1].tv_sec;
            only_now = only_now && times[1].tv_nsec == UTIME_NOW;
        }
    }
    if (!vfs_caller_owns(node)) {
        if (!only_now)
            return -EPERM;
        if (mask != 0 && !vfs_check_permission(node, 2))
            return -EACCES;
    }
    if (mask == 0)
        return 0;
    if (node->ops == &fat32_file_ops || node->ops == &unifs_file_ops) {
        // Dirty data written before the explicit timestamp must reach the
        // filesystem first. Otherwise close-time writeback can mark the file
        // modified again and replace the time the caller just selected.
        const int flush_result = pc_purge_vnode(node);
        if (flush_result != 0)
            return flush_result;
    }
    return vfs_setattr(node, &attrs, mask);
}

int vfs_utimens(const char *path, const struct timespec *times, bool follow_final)
{
    char resolved[512];
    vfs_resolve(path, resolved);
    int err = 0;
    VNode *node = vfs_lookup_vnode_ex_flags(resolved, &err, follow_final);
    if (!node)
        return -err;
    const int res = vfs_set_times(node, times);
    vfs_close_vnode(node);
    return res;
}

int vfs_futimens(int fd, const struct timespec *times)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    const int res = file->vnode ? vfs_set_times(file->vnode, times) : -EBADF;
    file_release(file);
    return res;
}

bool is_file_open(const char *path)
{
    if (!path || path[0] == '\0')
        return false;
    char resolved[512];
    vfs_resolve_relative_path("/", path, resolved);
    VNode *target = vfs_lookup_vnode(resolved);
    if (!target)
        return false;

    // Compare by file identity, not vnode pointer: filesystems allocate a
    // fresh vnode per lookup, so pointer equality never matches and the old
    // check made every "is this file open?" guard silently pass.
    bool found = vfs_file_has_mappings(target);
    const uint64_t sched_flags = scheduler_big_lock_irqsave();
    Process *start = scheduler_get_process_list();
    if (start) {
        const Process *curr = start;
        do {
            // Exited-but-unreaped zombies have no fd table; they cannot hold
            // the file open.
            if (!curr->fdtab) {
                curr = curr->next;
                continue;
            }
            for (int i = 0; i < MAX_OPEN_FILES; i++) {
                const VNode *other = curr->fdtab->fds[i].file ? curr->fdtab->fds[i].file->vnode : nullptr;
                if (other && vfs_is_same_file(other, target)) {
                    found = true;
                    break;
                }
            }
            if (found)
                break;
            curr = curr->next;
        } while (curr != start);
    }
    scheduler_big_unlock_irqrestore(sched_flags);

    // The page cache also keeps the file "in use": a pinned entry is being
    // read/written right now, and a dirty one holds data no flush has landed
    // yet. Unlinking underneath either would write stale bytes into
    // reallocated clusters on the later retry.
    if (!found)
        found = pc_file_busy(target);

    vfs_close_vnode(target);
    return found;
}
