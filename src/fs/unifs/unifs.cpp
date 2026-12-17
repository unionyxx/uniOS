#include <kernel/fs/unifs.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/sync/spinlock.h>
#include <kernel/syscall.h>
#include <libk/kstd.h>
#include <libk/kstring.h>
#include <uapi/dirent.h>
#include <uapi/errno.h>

using kstd::KBuffer;
using kstd::unique_ptr;
using kstring::string_view;

enum class UnifsType
{
    Unknown = 0,
    Text,
    Binary,
    Elf
};

enum class UnifsError
{
    Ok = 0,
    NotFound = -1,
    Exists = -2,
    Full = -3,
    NoMemory = -4,
    NameTooLong = -5,
    ReadOnly = -6,
    InUse = -7
};

static constexpr size_t MAX_FILES = 64;
static constexpr size_t MAX_FILENAME = 63;
static constexpr size_t MAX_FILE_SIZE = 1024 * 1024;

struct UniFSHeader
{
    char magic[8];
    uint64_t file_count;
} __attribute__((packed));

struct UniFSEntry
{
    char name[64];
    uint64_t offset;
    uint64_t size;
} __attribute__((packed));

struct UniFSFile
{
    string_view name;
    uint64_t size;
    const uint8_t *data;
};

enum class RAMKind : uint8_t
{
    File,
    HardLink,
    SymLink,
};

struct RAMFile
{
    char name[64];
    char link_target[64];
    RAMKind kind;
    bool hidden;
    uint8_t *data;
    uint64_t size;
    uint64_t capacity;
    bool used;
    // Bumped under g_ram_lock on every realloc/free/size change. Readers copy
    // outside the lock and retry when it moved, so a writer's free() can
    // never race an in-flight memcpy (the old UAF).
    uint64_t gen;
    // Times of a RAM file, guarded by g_ram_lock. Boot entries have none.
    int64_t atime;
    int64_t mtime;
    // Permission bits for a RAM directory. Regular-file modes follow content.
    uint32_t mode;
};

static uint8_t *g_fs_start = nullptr;
static UniFSHeader *g_boot_header = nullptr;
static UniFSEntry *g_boot_entries = nullptr;
static bool g_mounted = false;

static RAMFile g_ram_files[MAX_FILES];
static Spinlock g_ram_lock = SPINLOCK_INIT;

static void normalize_boot_entry_name(char *name)
{
    if (!name)
        return;

    // Bounded: an unterminated name must not walk into the entry's
    // offset/size fields (and rewrite them after range validation).
    for (size_t i = 0; i < sizeof(g_boot_entries[0].name) && name[i] != '\0'; i++) {
        if (name[i] == '\\')
            name[i] = '/';
    }
}

static const uint8_t ELF_MAGIC[] = {0x7F, 'E', 'L', 'F'};

[[nodiscard]] static UniFSEntry *find_boot_entry(string_view name)
{
    if (!g_mounted)
        return nullptr;

    for (uint64_t i = 0; i < g_boot_header->file_count; i++) {
        if (name == string_view(g_boot_entries[i].name)) {
            return &g_boot_entries[i];
        }
    }
    return nullptr;
}

[[nodiscard]] static RAMFile *find_ram_file(string_view name)
{
    RAMFile *hidden = nullptr;
    for (auto &file : g_ram_files) {
        if (!file.used || name != string_view(file.name))
            continue;
        if (!file.hidden)
            return &file;
        if (!hidden)
            hidden = &file;
    }
    return hidden;
}

[[nodiscard]] static RAMFile *find_visible_ram_file(string_view name)
{
    for (auto &file : g_ram_files) {
        if (file.used && !file.hidden && name == string_view(file.name))
            return &file;
    }
    return nullptr;
}

[[nodiscard]] static RAMFile *find_hidden_ram_file(string_view name)
{
    for (auto &file : g_ram_files) {
        if (file.used && file.hidden && name == string_view(file.name))
            return &file;
    }
    return nullptr;
}

[[nodiscard]] static string_view unifs_link_target(string_view name)
{
    if (auto *ram = find_ram_file(name); ram && ram->kind == RAMKind::HardLink)
        return string_view(ram->link_target);
    return name;
}

[[nodiscard]] static RAMFile *unifs_link_ram(string_view name)
{
    if (auto *hidden = find_hidden_ram_file(name))
        return hidden;
    return find_ram_file(name);
}

[[nodiscard]] static RAMFile *unifs_ram_for_lookup(string_view name)
{
    if (auto *alias = find_ram_file(name); alias && alias->kind == RAMKind::HardLink)
        return unifs_link_ram(string_view(alias->link_target));
    return find_ram_file(name);
}

[[nodiscard]] static RAMFile *unifs_ram_by_inode(uint64_t inode)
{
    if (inode < 0x100 || inode >= 0x100 + MAX_FILES)
        return nullptr;
    RAMFile *file = &g_ram_files[inode - 0x100];
    return file->used ? file : nullptr;
}

static uint64_t unifs_inode_number(string_view name);

[[nodiscard]] static RAMFile *find_free_slot()
{
    for (auto &file : g_ram_files) {
        if (!file.used)
            return &file;
    }
    return nullptr;
}

[[nodiscard]] static bool unifs_file_exists(string_view name)
{
    return find_visible_ram_file(name) || find_boot_entry(name);
}

[[nodiscard]] static uint64_t unifs_get_file_size(string_view name)
{
    const string_view target = unifs_link_target(name);
    if (auto *ram = unifs_ram_for_lookup(name))
        return ram->size;
    if (auto *boot = find_boot_entry(target))
        return boot->size;
    return 0;
}

[[nodiscard]] static bool unifs_open_into(string_view name, UniFSFile &out_file)
{
    if (auto *ram = find_ram_file(name)) {
        if (ram->kind == RAMKind::HardLink) {
            if (auto *target = unifs_link_ram(string_view(ram->link_target))) {
                out_file.name = target->name;
                out_file.size = target->size;
                out_file.data = target->data;
                return true;
            }
            return unifs_open_into(string_view(ram->link_target), out_file);
        }
        if (ram->kind == RAMKind::SymLink) {
            out_file.name = ram->name;
            out_file.size = kstring::strlen(ram->link_target);
            out_file.data = reinterpret_cast<const uint8_t *>(ram->link_target);
            return true;
        }
        out_file.name = ram->name;
        out_file.size = ram->size;
        out_file.data = ram->data;
        return true;
    }
    if (auto *boot = find_boot_entry(name)) {
        out_file.name = boot->name;
        out_file.size = boot->size;
        out_file.data = g_fs_start + boot->offset;
        return true;
    }
    return false;
}

[[nodiscard]] static UnifsError unifs_create(string_view name)
{
    if (name.empty())
        return UnifsError::NotFound;
    if (name.size() > MAX_FILENAME)
        return UnifsError::NameTooLong;
    if (find_visible_ram_file(name))
        return UnifsError::Exists;

    uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    // Re-validate under the lock: the lockless check above raced a concurrent
    // create of the same name (duplicate RAMFiles) on another core.
    if (find_visible_ram_file(name)) {
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return UnifsError::Exists;
    }
    RAMFile *slot = find_free_slot();
    if (!slot) {
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return UnifsError::Full;
    }

    kstring::strncpy(slot->name, name.data(), MAX_FILENAME);
    slot->name[MAX_FILENAME] = '\0';
    slot->data = nullptr;
    slot->size = 0;
    slot->capacity = 0;
    slot->used = true;
    slot->kind = RAMKind::File;
    slot->hidden = false;
    slot->link_target[0] = '\0';
    slot->atime = slot->mtime = vfs_now();
    slot->mode = 0755;
    spinlock_release_irqrestore(&g_ram_lock, flags);

    return UnifsError::Ok;
}

[[nodiscard]] static UnifsError unifs_create_alias(string_view name, string_view target, RAMKind kind)
{
    if (name.empty() || target.empty() || name.size() > MAX_FILENAME || target.size() > MAX_FILENAME)
        return UnifsError::NameTooLong;
    if ((kind == RAMKind::HardLink && name == target) || find_visible_ram_file(name))
        return UnifsError::Exists;

    const uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    if (find_visible_ram_file(name)) {
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return UnifsError::Exists;
    }
    RAMFile *slot = find_free_slot();
    if (!slot) {
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return UnifsError::Full;
    }
    kstring::strncpy(slot->name, name.data(), MAX_FILENAME);
    slot->name[MAX_FILENAME] = '\0';
    kstring::strncpy(slot->link_target, target.data(), MAX_FILENAME);
    slot->link_target[MAX_FILENAME] = '\0';
    slot->data = nullptr;
    slot->size = slot->capacity = 0;
    slot->kind = kind;
    slot->hidden = false;
    slot->used = true;
    slot->atime = slot->mtime = vfs_now();
    slot->mode = 0755;
    spinlock_release_irqrestore(&g_ram_lock, flags);
    return UnifsError::Ok;
}

static void unifs_remove_slot(RAMFile *file)
{
    free(file->data);
    file->data = nullptr;
    file->size = file->capacity = 0;
    file->used = false;
    file->hidden = false;
    file->kind = RAMKind::File;
    file->name[0] = '\0';
    file->link_target[0] = '\0';
    file->gen++;
}

[[nodiscard]] static uint64_t unifs_alias_count(string_view target)
{
    uint64_t count = 0;
    for (auto &file : g_ram_files) {
        if (file.used && file.kind == RAMKind::HardLink && target == string_view(file.link_target))
            count++;
    }
    return count;
}

[[nodiscard]] static uint64_t unifs_link_count(string_view target)
{
    uint64_t count = unifs_alias_count(target);
    if (find_boot_entry(target))
        count++;
    else if (!find_hidden_ram_file(target)) {
        if (auto *primary = find_visible_ram_file(target); primary && primary->kind == RAMKind::File)
            count++;
    }
    return count;
}

static void unifs_free_orphaned_target(string_view target)
{
    if (unifs_alias_count(target) != 0)
        return;
    if (auto *hidden = find_hidden_ram_file(target))
        unifs_remove_slot(hidden);
}

[[nodiscard]] static UnifsError unifs_write(string_view name, const void *data, uint64_t size)
{
    if (size > MAX_FILE_SIZE)
        return UnifsError::NoMemory;

    RAMFile *file = find_ram_file(name);
    if (!file) {
        if (auto err = unifs_create(name); err != UnifsError::Ok)
            return err;
        file = find_ram_file(name);
    } else if (is_file_open(file->name)) {
        return UnifsError::InUse;
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    // Re-validate under the lock: the file may have been created/found
    // outside it and raced a delete/recreate.
    RAMFile *locked = find_ram_file(name);
    if (!locked || locked != file) {
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return UnifsError::NotFound;
    }
    if (size > file->capacity) {
        free(file->data);
        file->data = static_cast<uint8_t *>(malloc(size));
        if (!file->data) {
            file->size = 0;
            file->capacity = 0;
            file->gen++;
            spinlock_release_irqrestore(&g_ram_lock, flags);
            return UnifsError::NoMemory;
        }
        file->capacity = size;
        file->gen++;
    }

    if (data && size > 0)
        kstring::memcpy(file->data, data, size);
    file->size = size;
    file->mtime = vfs_now();
    file->gen++;
    spinlock_release_irqrestore(&g_ram_lock, flags);

    return UnifsError::Ok;
}

[[nodiscard]] static UnifsError unifs_delete(string_view name)
{
    // Without a tombstone there is no way to hide a boot entry. Refuse the
    // operation instead of reporting success while the name remains visible.
    if (find_boot_entry(name))
        return UnifsError::ReadOnly;
    RAMFile *file = find_visible_ram_file(name);
    if (!file)
        return UnifsError::NotFound;

    if (is_file_open(file->name) || (file->kind == RAMKind::HardLink && is_file_open(file->link_target)))
        return UnifsError::InUse;

    const uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    RAMFile *victim = find_visible_ram_file(name);
    if (!victim || victim != file) {
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return UnifsError::NotFound;
    }
    if (file->kind == RAMKind::File && unifs_alias_count(name) != 0) {
        file->hidden = true;
        file->gen++;
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return UnifsError::Ok;
    }

    const RAMKind kind = file->kind;
    char target[64];
    kstring::strncpy(target, file->link_target, sizeof(target) - 1);
    target[sizeof(target) - 1] = '\0';
    unifs_remove_slot(file);
    spinlock_release_irqrestore(&g_ram_lock, flags);
    if (kind == RAMKind::HardLink)
        unifs_free_orphaned_target(string_view(target));
    return UnifsError::Ok;
}

static int64_t unifs_vfs_read(VNode *node, void *buf, uint64_t size, uint64_t offset, File *)
{
    if (node->is_dir)
        return -EISDIR;

    const string_view name(static_cast<const char *>(node->fs_data));

    // RAM files mutate (realloc/free) under g_ram_lock: snapshot under the
    // lock, copy outside it (exec-sized reads must not mask IRQs for the
    // whole transfer), and retry if the generation moved. Boot entries are
    // immutable, so they need no retry.
    for (int retry = 0; retry < 8; retry++) {
        const uint8_t *src = nullptr;
        uint64_t src_size = 0;
        uint64_t gen_start = 0;
        bool is_ram = false;

        {
            uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
            RAMFile *ram = unifs_ram_by_inode(node->inode_id);
            if (!ram)
                ram = unifs_link_ram(name);
            if (ram) {
                src = ram->data;
                src_size = ram->size;
                gen_start = ram->gen;
                is_ram = true;
            } else if (auto *boot = find_boot_entry(name)) {
                src = g_fs_start + boot->offset;
                src_size = boot->size;
            }
            spinlock_release_irqrestore(&g_ram_lock, flags);
        }

        if (!src || offset >= src_size)
            return is_ram ? 0 : 0;

        const uint64_t to_read = (size < src_size - offset) ? size : src_size - offset;
        kstring::memcpy(buf, src + offset, to_read);

        if (!is_ram)
            return static_cast<int64_t>(to_read);

        {
            uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
            RAMFile *ram = unifs_ram_by_inode(node->inode_id);
            const uint64_t gen_end = ram ? ram->gen : gen_start + 1; // deleted = moved
            spinlock_release_irqrestore(&g_ram_lock, flags);
            if (gen_end == gen_start)
                return static_cast<int64_t>(to_read);
        }
        // A writer reallocated/freed the buffer mid-copy: retry with the new
        // snapshot.
    }

    return -EIO; // lost the race repeatedly
}

static int64_t unifs_vfs_write(VNode *node, const void *buf, uint64_t size, uint64_t offset, File *)
{
    if (node->is_dir)
        return -EISDIR;
    string_view name(static_cast<const char *>(node->fs_data));

    RAMFile *file = unifs_ram_by_inode(node->inode_id);
    if (!file)
        file = unifs_link_ram(name);
    if (!file) {
        auto *boot = find_boot_entry(name);
        if (!boot)
            return -ENOENT;
        // COW: create RAM file and copy boot data
        if (unifs_create(name) != UnifsError::Ok)
            return -EIO;
        node->inode_id = unifs_inode_number(name);
        file = unifs_ram_by_inode(node->inode_id);

        uint8_t *boot_data_copy = nullptr;
        if (boot->size > 0) {
            boot_data_copy = static_cast<uint8_t *>(malloc(boot->size));
            if (!boot_data_copy)
                return -ENOMEM;
            kstring::memcpy(boot_data_copy, g_fs_start + boot->offset, boot->size);
        }

        uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
        file->data = boot_data_copy;
        file->size = boot->size;
        file->capacity = boot->size;
        spinlock_release_irqrestore(&g_ram_lock, flags);
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    // Re-validate under the lock: the lookup above raced a delete/recreate.
    RAMFile *locked = unifs_ram_by_inode(node->inode_id);
    if (!locked || locked != file) {
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return -ENOENT;
    }
    if (offset > MAX_FILE_SIZE || size > MAX_FILE_SIZE - offset) {
        spinlock_release_irqrestore(&g_ram_lock, flags);
        return -ENOSPC;
    }
    uint64_t new_end = offset + size;

    if (new_end > file->capacity) {
        uint64_t new_cap = (new_end * 2 > MAX_FILE_SIZE) ? MAX_FILE_SIZE : new_end * 2;
        uint8_t *new_data = static_cast<uint8_t *>(malloc(new_cap));
        if (!new_data) {
            spinlock_release_irqrestore(&g_ram_lock, flags);
            return -ENOMEM;
        }

        if (file->data) {
            kstring::memcpy(new_data, file->data, file->size);
            free(file->data);
        } else {
            kstring::zero_memory(new_data, new_cap);
        }
        // Sparse writes (seek past EOF, then write) leave the gap
        // [file->size, offset) as raw malloc memory: it becomes readable file
        // data, leaking kernel heap contents to userspace. Zero it.
        if (offset > file->size)
            kstring::zero_memory(new_data + file->size, offset - file->size);
        file->data = new_data;
        file->capacity = new_cap;
        file->gen++;
    } else if (offset > file->size) {
        // Growing within the existing capacity: the gap is uninitialized
        // malloc memory from an earlier write with the same hazard.
        kstring::zero_memory(file->data + file->size, offset - file->size);
        file->gen++;
    }

    kstring::memcpy(file->data + offset, buf, size);
    if (new_end > file->size) {
        file->size = new_end;
        file->gen++;
    }
    spinlock_release_irqrestore(&g_ram_lock, flags);

    return static_cast<int64_t>(size);
}

static int unifs_vfs_truncate(VNode *node, uint64_t size)
{
    if (node->is_dir)
        return -EISDIR;
    if (size > MAX_FILE_SIZE)
        return -ENOSPC;
    string_view name(static_cast<const char *>(node->fs_data));

    RAMFile *file = unifs_ram_by_inode(node->inode_id);
    if (!file)
        file = unifs_link_ram(name);
    if (!file) {
        auto *boot_entry = find_boot_entry(name);
        if (!boot_entry)
            return -ENOENT;
        // Copy-on-Write for truncation too
        if (unifs_create(name) != UnifsError::Ok)
            return -EIO;
        node->inode_id = unifs_inode_number(name);
        file = unifs_ram_by_inode(node->inode_id);
        if (size > 0 && boot_entry->size > 0) {
            uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
            file->data = static_cast<uint8_t *>(malloc(boot_entry->size));
            if (file->data) {
                kstring::memcpy(file->data, g_fs_start + boot_entry->offset, boot_entry->size);
                file->size = boot_entry->size;
                file->capacity = boot_entry->size;
            }
            spinlock_release_irqrestore(&g_ram_lock, flags);
            if (!file->data)
                return -ENOMEM;
        }
    }

    uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    int result = 0;
    if (size <= file->capacity) {
        file->size = size;
    } else {
        // Grow: the extension reads back as zeros.
        uint8_t *new_data = static_cast<uint8_t *>(malloc(size));
        if (!new_data) {
            result = -ENOMEM;
        } else {
            kstring::memcpy(new_data, file->data, file->size);
            kstring::zero_memory(new_data + file->size, size - file->size);
            free(file->data);
            file->data = new_data;
            file->size = size;
            file->capacity = size;
        }
    }
    if (result == 0) {
        file->mtime = vfs_now();
        node->mtime = file->mtime;
    }
    file->gen++;
    spinlock_release_irqrestore(&g_ram_lock, flags);
    node->size = size;
    return result;
}

static int unifs_errno(UnifsError err);

static int unifs_vfs_rename(VNode *old_dir, const char *old_name, VNode *new_dir, const char *new_name)
{
    const char *old_prefix = static_cast<const char *>(old_dir->fs_data);
    const char *new_prefix = static_cast<const char *>(new_dir->fs_data);

    char old_path[256], new_path[256];
    kstring::strncpy(old_path, old_prefix ? old_prefix : "", 255);
    kstring::strncat(old_path, old_name, 255 - kstring::strlen(old_path));

    kstring::strncpy(new_path, new_prefix ? new_prefix : "", 255);
    kstring::strncat(new_path, new_name, 255 - kstring::strlen(new_path));

    // Check if source exists. A boot entry cannot be moved away without a
    // tombstone, so do not copy it and falsely report that the old name moved.
    if (!unifs_file_exists(old_path)) {
        char directory_path[256];
        kstring::strncpy(directory_path, old_path, 255);
        kstring::strncat(directory_path, "/", 255 - kstring::strlen(directory_path));
        // Directory trees need the utility's copy-and-delete fallback; this
        // backend renames regular files only.
        if (unifs_file_exists(directory_path))
            return -EOPNOTSUPP;
        return -ENOENT;
    }
    if (find_boot_entry(old_path))
        return -EROFS;
    if (string_view(old_path) == string_view(new_path))
        return 0;

    if (auto *old_file = find_ram_file(old_path)) {
        if (old_file->kind != RAMKind::File) {
            const RAMKind kind = old_file->kind;
            char target[64];
            kstring::strncpy(target, old_file->link_target, sizeof(target) - 1);
            target[sizeof(target) - 1] = '\0';
            if (unifs_file_exists(new_path)) {
                const UnifsError removed = unifs_delete(new_path);
                if (removed != UnifsError::Ok)
                    return removed == UnifsError::ReadOnly ? -EROFS : -EIO;
            }
            const UnifsError created = unifs_create_alias(new_path, target, kind);
            if (created != UnifsError::Ok)
                return unifs_errno(created);
            const UnifsError removed = unifs_delete(old_path);
            return removed == UnifsError::Ok ? 0 : unifs_errno(removed);
        }
        if (unifs_alias_count(old_path) != 0) {
            if (unifs_file_exists(new_path)) {
                const UnifsError removed = unifs_delete(new_path);
                if (removed != UnifsError::Ok)
                    return removed == UnifsError::ReadOnly ? -EROFS : -EIO;
            }
            const UnifsError created = unifs_create_alias(new_path, old_path, RAMKind::HardLink);
            if (created != UnifsError::Ok)
                return unifs_errno(created);
            old_file->hidden = true;
            old_file->gen++;
            return 0;
        }
    }

    // Check if dest exists - if so, delete it first (atomic rename behavior)
    if (unifs_file_exists(new_path)) {
        const UnifsError removed = unifs_delete(new_path);
        if (removed != UnifsError::Ok)
            return removed == UnifsError::ReadOnly ? -EROFS : -EIO;
    }

    // Create new entry
    if (unifs_create(new_path) != UnifsError::Ok)
        return -EIO;

    RAMFile *old_file = find_ram_file(old_path);
    RAMFile *new_file = find_ram_file(new_path);

    if (old_file && new_file) {
        // Copy data from old to new
        uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
        new_file->data = old_file->data;
        new_file->size = old_file->size;
        new_file->capacity = old_file->capacity;
        new_file->atime = old_file->atime;
        new_file->mtime = old_file->mtime;
        new_file->mode = old_file->mode;
        new_file->gen++;

        // Clear old file entry so it doesn't free the data we just stole.
        // The slot is retired here (the compensating unifs_delete below is a
        // no-op), so retire the counter too: it used to drift upward on every
        // RAM-file rename.
        old_file->data = nullptr;
        old_file->size = 0;
        old_file->capacity = 0;
        old_file->used = false;
        old_file->gen++;
        spinlock_release_irqrestore(&g_ram_lock, flags);

        static_cast<void>(unifs_delete(old_path));
        return 0;
    } else {
        // If it was a boot file, we need a different approach
        auto *boot_entry = find_boot_entry(old_path);
        if (boot_entry) {
            uint64_t size = boot_entry->size;
            uint8_t *data = g_fs_start + boot_entry->offset;
            if (unifs_write(new_path, data, size) == UnifsError::Ok) {
                // We can't "delete" a boot file, but it's now "hidden" by the RAM entry if we created one
                return 0;
            }
        }
    }

    return -EIO;
}

// VFS ops report -errno; the RAM overlay's own error enum maps onto it.
static int unifs_errno(UnifsError err)
{
    switch (err) {
        case UnifsError::Exists:
            return -EEXIST;
        case UnifsError::Full:
        case UnifsError::NoMemory:
            return -ENOSPC;
        case UnifsError::NameTooLong:
            return -ENAMETOOLONG;
        case UnifsError::NotFound:
            return -ENOENT;
        case UnifsError::ReadOnly:
            return -EROFS;
        case UnifsError::InUse:
            return -EBUSY;
        case UnifsError::Ok:
            return 0;
    }
    return -EIO;
}

static void unifs_vfs_close(VNode *node)
{
    if (node->fs_data) {
        free(node->fs_data);
        node->fs_data = nullptr;
    }
}

// A boot-image entry has no stored form to change. RAM entries keep their
// times; a regular file's mode follows its content, while a directory stores
// the permission bits given to mkdir or chmod.
static int unifs_vfs_setattr(VNode *node, const VfsAttrs *attrs, uint32_t mask)
{
    string_view name(static_cast<const char *>(node->fs_data));

    int result = 0;
    const uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    RAMFile *file = unifs_ram_by_inode(node->inode_id);
    if (!file)
        file = unifs_link_ram(name);
    if (!file) {
        result = -EROFS;
    } else {
        if (mask & VFS_ATTR_MODE) {
            if (node->is_dir) {
                file->mode = attrs->mode & 07777u;
                node->mode = S_IFDIR | file->mode;
            } else if ((attrs->mode & 07777u) != (node->mode & 07777u))
                result = -EPERM;
            else
                file->mode = attrs->mode & 07777u;
        }
        if (result == 0 && (mask & VFS_ATTR_ATIME)) {
            file->atime = attrs->atime;
            node->atime = attrs->atime;
        }
        if (result == 0 && (mask & VFS_ATTR_MTIME)) {
            file->mtime = attrs->mtime;
            node->mtime = attrs->mtime;
            node->ctime = attrs->mtime;
        }
    }
    spinlock_release_irqrestore(&g_ram_lock, flags);
    return result;
}

static VNode *unifs_vfs_lookup(VNode *dir, const char *name);
static int unifs_vfs_getdent(VNode *node, uint64_t index, VfsDirent *out);
static int unifs_vfs_create(VNode *dir, const char *name);
static int unifs_vfs_mkdir(VNode *dir, const char *name, mode_t mode);
static int unifs_vfs_unlink(VNode *dir, const char *name);
static int unifs_vfs_link(VNode *old_dir, const char *old_name, VNode *new_dir, const char *new_name);
static int unifs_vfs_symlink(VNode *dir, const char *name, const char *target);
static int unifs_vfs_readlink(VNode *node, char *out, size_t capacity);

VNodeOps unifs_file_ops = {.read = unifs_vfs_read,
                           .write = unifs_vfs_write,
                           .getdent = nullptr,
                           .poll = nullptr,
                           .ioctl = nullptr,
                           .lookup = nullptr,
                           .create = nullptr,
                           .mkdir = nullptr,
                           .unlink = nullptr,
                           .rename = nullptr,
                           .link = nullptr,
                           .symlink = nullptr,
                           .readlink = unifs_vfs_readlink,
                           .truncate = unifs_vfs_truncate,
                           .setattr = unifs_vfs_setattr,
                           .sync = nullptr,
                           .close = unifs_vfs_close};

VNodeOps unifs_dir_ops = {.read = nullptr,
                          .write = nullptr,
                          .getdent = unifs_vfs_getdent,
                          .poll = nullptr,
                          .ioctl = nullptr,
                          .lookup = unifs_vfs_lookup,
                          .create = unifs_vfs_create,
                          .mkdir = unifs_vfs_mkdir,
                          .unlink = unifs_vfs_unlink,
                          .rename = unifs_vfs_rename,
                          .link = unifs_vfs_link,
                          .symlink = unifs_vfs_symlink,
                          .readlink = nullptr,
                          .truncate = nullptr,
                          .setattr = unifs_vfs_setattr,
                          .sync = nullptr,
                          .close = unifs_vfs_close};

[[nodiscard]] uint64_t unifs_get_file_count()
{
    uint64_t count = 0;
    if (g_mounted) {
        for (uint64_t i = 0; i < g_boot_header->file_count; i++) {
            if (!find_visible_ram_file(g_boot_entries[i].name))
                count++;
        }
    }
    for (auto &file : g_ram_files) {
        if (file.used && !file.hidden)
            count++;
    }
    return count;
}

[[nodiscard]] static string_view unifs_get_entry_name(uint64_t index)
{
    uint64_t visible_idx = 0;
    if (g_mounted) {
        for (uint64_t i = 0; i < g_boot_header->file_count; i++) {
            if (find_visible_ram_file(g_boot_entries[i].name))
                continue;
            if (visible_idx == index)
                return g_boot_entries[i].name;
            visible_idx++;
        }
    }

    uint64_t ram_index = index - visible_idx;
    uint64_t found = 0;
    for (auto &file : g_ram_files) {
        if (file.used && !file.hidden) {
            if (found == ram_index)
                return file.name;
            found++;
        }
    }
    return "";
}

// Directory names are implicit (a path prefix), so their inode number is a
// hash of the prefix; files get a stable number from their table slot.
static uint64_t unifs_inode_number(string_view name)
{
    const string_view target = unifs_link_target(name);
    if (auto *ram = unifs_ram_for_lookup(name))
        return 0x100 + static_cast<uint64_t>(ram - g_ram_files);
    if (auto *boot = find_boot_entry(target))
        return 1 + static_cast<uint64_t>(boot - g_boot_entries);

    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < name.size(); i++) {
        hash ^= static_cast<uint8_t>(name[i]);
        hash *= 0x100000001b3ULL;
    }
    return hash | 0x100000000ULL;
}

// Whether a file is a program, which is the only way it could ever be run.
// RAM files can be freed under g_ram_lock, so the header is read under it.
[[nodiscard]] static bool unifs_is_program(string_view name)
{
    const uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    UniFSFile file = {};
    bool program = unifs_open_into(name, file) && file.size >= 2;
    if (program) {
        const bool elf =
            file.size >= sizeof(ELF_MAGIC) && kstring::memcmp(file.data, ELF_MAGIC, sizeof(ELF_MAGIC)) == 0;
        const bool script = file.data[0] == '#' && file.data[1] == '!';
        program = elf || script;
    }
    spinlock_release_irqrestore(&g_ram_lock, flags);
    return program;
}

static VNode *unifs_vfs_lookup(VNode *dir, const char *name)
{
    if (!dir->is_dir)
        return nullptr;
    string_view n_view(name);
    if (n_view.empty() || n_view.data()[0] == '/')
        return nullptr;

    const char *prefix = static_cast<const char *>(dir->fs_data);
    char path[256];
    kstring::strncpy(path, prefix ? prefix : "", 255);
    kstring::strncat(path, name, 255 - kstring::strlen(path));

    string_view p_view(path);
    if (auto *link = find_ram_file(p_view); link && !link->hidden && link->kind == RAMKind::SymLink) {
        char *name_copy = static_cast<char *>(malloc(p_view.size() + 1));
        if (!name_copy)
            return nullptr;
        kstring::strncpy(name_copy, p_view.data(), p_view.size());
        name_copy[p_view.size()] = '\0';
        VNode *node = vfs_create_vnode(unifs_inode_number(p_view), kstring::strlen(link->link_target), false,
                                       &unifs_file_ops, name_copy);
        if (node) {
            node->mode = S_IFLNK | 0777;
            node->nlink = 1;
            node->atime = link->atime;
            node->mtime = link->mtime;
            node->ctime = link->mtime;
        }
        return node;
    }

    if (unifs_file_exists(p_view)) {
        string_view real_name;
        if (auto *ram = find_ram_file(p_view); ram && ram->kind == RAMKind::HardLink)
            real_name = string_view(ram->link_target);
        else if (ram)
            real_name = ram->name;
        else
            real_name = find_boot_entry(p_view)->name;

        if (!real_name.empty() && real_name.data()[real_name.size() - 1] != '/') {
            char *name_copy = static_cast<char *>(malloc(real_name.size() + 1));
            if (!name_copy)
                return nullptr;
            kstring::strncpy(name_copy, real_name.data(), real_name.size());
            name_copy[real_name.size()] = '\0';
            VNode *node = vfs_create_vnode(unifs_inode_number(p_view), unifs_get_file_size(p_view), false,
                                           &unifs_file_ops, name_copy);
            // The image records no mode bits, so a file's mode follows its
            // content: a program carries the execute bits and nothing else
            // does.
            if (node) {
                node->mode = S_IFREG | (unifs_is_program(p_view) ? 0755 : 0644);
                node->nlink = unifs_link_count(real_name);
                // Only a file written into the overlay has times of its own.
                if (auto *written = unifs_ram_for_lookup(p_view)) {
                    node->atime = written->atime;
                    node->mtime = written->mtime;
                    node->ctime = written->mtime;
                }
            }
            return node;
        }
    }

    char dir_path[256];
    kstring::strncpy(dir_path, path, 255);
    kstring::strncat(dir_path, "/", 255 - kstring::strlen(dir_path));
    string_view dp_view(dir_path);
    if (unifs_file_exists(dp_view)) {
        string_view real_name;
        if (auto *ram = find_ram_file(dp_view))
            real_name = ram->name;
        else
            real_name = find_boot_entry(dp_view)->name;

        char *name_copy = static_cast<char *>(malloc(real_name.size() + 1));
        if (!name_copy)
            return nullptr;
        kstring::strncpy(name_copy, real_name.data(), real_name.size());
        name_copy[real_name.size()] = '\0';
        VNode *dir_node = vfs_create_vnode(unifs_inode_number(dp_view), 0, true, &unifs_dir_ops, name_copy);
        if (dir_node) {
            dir_node->nlink = 2;
            if (auto *written = find_ram_file(dp_view)) {
                dir_node->mode = S_IFDIR | (written->mode & 07777u);
                dir_node->atime = written->atime;
                dir_node->mtime = written->mtime;
                dir_node->ctime = written->mtime;
            }
        }
        return dir_node;
    }

    return nullptr;
}

// Fills entry `index` of the directory named by the node's path prefix.
// Directories are implicit: an entry whose name continues past this prefix
// stands for the next path component, reported once.
static int unifs_vfs_getdent(VNode *node, uint64_t index, VfsDirent *out)
{
    if (!node->is_dir)
        return -ENOTDIR;

    const char *prefix = static_cast<const char *>(node->fs_data);
    size_t prefix_len = kstring::strlen(prefix);

    // Normalize prefix: skip leading slash
    const char *p_ptr = prefix;
    if (*p_ptr == '/') {
        p_ptr++;
        prefix_len--;
    }

    uint64_t found_count = 0;
    uint64_t total_boot = g_mounted ? g_boot_header->file_count : 0;
    uint64_t total_ram = MAX_FILES;

    for (uint64_t i = 0; i < total_boot + total_ram; i++) {
        string_view entry_full;
        RAMKind kind = RAMKind::File;
        if (i < total_boot) {
            entry_full = g_boot_entries[i].name;
        } else {
            uint64_t ram_idx = i - total_boot;
            if (ram_idx >= MAX_FILES || !g_ram_files[ram_idx].used || g_ram_files[ram_idx].hidden)
                continue;
            entry_full = g_ram_files[ram_idx].name;
            kind = g_ram_files[ram_idx].kind;
        }

        if (entry_full.empty())
            continue;

        // Normalize entry: skip leading slash
        const char *e_ptr = entry_full.data();
        size_t e_len = entry_full.size();
        if (e_len > 0 && e_ptr[0] == '/') {
            e_ptr++;
            e_len--;
        }

        // Entry must start with normalized prefix
        if (e_len < prefix_len)
            continue;
        if (prefix_len > 0 && kstring::strncmp(e_ptr, p_ptr, prefix_len) != 0)
            continue;

        // Component is the part after prefix
        const char *sub = e_ptr + prefix_len;
        if (prefix_len > 0 && *sub == '/')
            sub++;
        if (*sub == '\0')
            continue;

        // Isolate immediate component
        char comp[64];
        const char *slash = kstring::strchr(sub, '/');
        size_t comp_len = slash ? (size_t)(slash - sub) : kstring::strlen(sub);

        if (comp_len == 0)
            continue;
        if (comp_len > 63)
            comp_len = 63;
        kstring::strncpy(comp, sub, comp_len);
        comp[comp_len] = '\0';

        // Check for duplicates in already found unique entries
        bool is_duplicate = false;
        for (uint64_t j = 0; j < i; j++) {
            string_view prev_full;
            if (j < total_boot)
                prev_full = g_boot_entries[j].name;
            else {
                uint64_t r_idx = j - total_boot;
                if (r_idx < MAX_FILES && g_ram_files[r_idx].used && !g_ram_files[r_idx].hidden)
                    prev_full = g_ram_files[r_idx].name;
                else
                    continue;
            }

            const char *pe_ptr = prev_full.data();
            size_t pe_len = prev_full.size();
            if (pe_len > 0 && pe_ptr[0] == '/') {
                pe_ptr++;
                pe_len--;
            }

            if (pe_len >= prefix_len && (prefix_len == 0 || kstring::strncmp(pe_ptr, p_ptr, prefix_len) == 0)) {
                const char *p_sub = pe_ptr + prefix_len;
                if (prefix_len > 0 && *p_sub == '/')
                    p_sub++;
                if (*p_sub == '\0')
                    continue;

                const char *p_slash = kstring::strchr(p_sub, '/');
                size_t p_comp_len = p_slash ? (size_t)(p_slash - p_sub) : kstring::strlen(p_sub);

                if (p_comp_len == comp_len) {
                    if (kstring::strncmp(sub, p_sub, comp_len) == 0) {
                        is_duplicate = true;
                        break;
                    }
                }
            }
        }

        if (!is_duplicate) {
            if (found_count == index) {
                out->ino = unifs_inode_number(entry_full);
                out->type = slash ? DT_DIR : (kind == RAMKind::SymLink ? DT_LNK : DT_REG);
                kstring::strncpy(out->name, comp, sizeof(out->name) - 1);
                out->name[sizeof(out->name) - 1] = '\0';
                return 0;
            }
            found_count++;
        }
    }

    return -ENOENT;
}

// Every directory op addresses the entry by its full path: the directory's
// own prefix (fs_data) plus the component name.
static void unifs_child_path(VNode *dir, const char *name, char *out)
{
    const char *prefix = static_cast<const char *>(dir->fs_data);
    kstring::strncpy(out, prefix ? prefix : "", 255);
    kstring::strncat(out, name, 255 - kstring::strlen(out));
}

static int unifs_vfs_link(VNode *old_dir, const char *old_name, VNode *new_dir, const char *new_name)
{
    char old_path[256];
    char new_path[256];
    unifs_child_path(old_dir, old_name, old_path);
    unifs_child_path(new_dir, new_name, new_path);
    if (unifs_file_exists(new_path))
        return -EEXIST;

    string_view old_view(old_path);
    if (auto *old_file = find_ram_file(old_view)) {
        if (old_file->kind == RAMKind::SymLink)
            return -EPERM;
        if (old_file->kind == RAMKind::HardLink)
            old_view = string_view(old_file->link_target);
    }
    if (!find_ram_file(old_view) && !find_boot_entry(old_view))
        return -ENOENT;
    char directory_path[256];
    kstring::strncpy(directory_path, old_view.data(), old_view.size());
    directory_path[old_view.size()] = '\0';
    kstring::strncat(directory_path, "/", 255 - kstring::strlen(directory_path));
    if (unifs_file_exists(directory_path))
        return -EPERM;
    return unifs_errno(unifs_create_alias(new_path, old_view, RAMKind::HardLink));
}

static int unifs_vfs_symlink(VNode *dir, const char *name, const char *target)
{
    char path[256];
    unifs_child_path(dir, name, path);
    if (unifs_file_exists(path))
        return -EEXIST;
    return unifs_errno(unifs_create_alias(path, target, RAMKind::SymLink));
}

static int unifs_vfs_readlink(VNode *node, char *out, size_t capacity)
{
    const auto *link = find_ram_file(static_cast<const char *>(node->fs_data));
    if (!link || link->kind != RAMKind::SymLink)
        return -EINVAL;
    const size_t length = kstring::strlen(link->link_target);
    if (length + 1 > capacity)
        return -ENAMETOOLONG;
    kstring::memcpy(out, link->link_target, length);
    out[length] = '\0';
    return 0;
}

static int unifs_vfs_create(VNode *dir, const char *name)
{
    char path[256];
    unifs_child_path(dir, name, path);
    return unifs_errno(unifs_create(path));
}

// Directories are implicit: a trailing-slash entry marks the name.
static int unifs_vfs_mkdir(VNode *dir, const char *name, mode_t mode)
{
    char path[256];
    unifs_child_path(dir, name, path);
    kstring::strncat(path, "/", 255 - kstring::strlen(path));
    const UnifsError created = unifs_create(path);
    if (created != UnifsError::Ok)
        return unifs_errno(created);
    const uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    if (RAMFile *written = find_ram_file(path))
        written->mode = mode & 07777u;
    spinlock_release_irqrestore(&g_ram_lock, flags);
    return 0;
}

static int unifs_vfs_unlink(VNode *dir, const char *name)
{
    if (!dir || !name || name[0] == '\0')
        return -ENOENT;
    char path[256];
    unifs_child_path(dir, name, path);

    UnifsError err = unifs_delete(path);
    if (err == UnifsError::NotFound) {
        kstring::strncat(path, "/", 255 - kstring::strlen(path));
        err = unifs_delete(path);
    }
    return unifs_errno(err);
}

VNode *unifs_get_root()
{
    char *root_prefix = static_cast<char *>(malloc(1));
    if (!root_prefix)
        return nullptr;
    root_prefix[0] = '\0';
    return vfs_create_vnode(0, 0, true, &unifs_dir_ops, root_prefix);
}

void unifs_init(void *start_addr, uint64_t image_size)
{
    for (auto &file : g_ram_files) {
        file.used = false;
        file.data = nullptr;
        file.size = 0;
        file.capacity = 0;
    }

    if (!start_addr) {
        g_mounted = false;
        return;
    }

    g_fs_start = static_cast<uint8_t *>(start_addr);
    g_boot_header = reinterpret_cast<UniFSHeader *>(g_fs_start);
    g_boot_entries = reinterpret_cast<UniFSEntry *>(g_fs_start + sizeof(UniFSHeader));
    g_mounted = (kstring::memcmp(g_boot_header->magic, UNIFS_MAGIC, 8) == 0);
    if (!g_mounted)
        return;

    // Validate the image before trusting any of its arithmetic: a torn or
    // corrupt unifs.img must not send lookups/reads out of bounds.
    uint64_t table_bytes = 0;
    if (__builtin_mul_overflow(g_boot_header->file_count, sizeof(UniFSEntry), &table_bytes) ||
        sizeof(UniFSHeader) + table_bytes > image_size || g_boot_header->file_count > MAX_FILES * 4) {
        g_mounted = false;
        return;
    }
    for (uint64_t i = 0; i < g_boot_header->file_count; i++) {
        const UniFSEntry &e = g_boot_entries[i];
        uint64_t end = 0;
        if (__builtin_add_overflow(e.offset, e.size, &end) || end > image_size) {
            g_mounted = false;
            return;
        }
        // Names must be NUL-terminated within their 64 bytes: an unterminated
        // name makes every string_view walk into the offset/size fields.
        bool terminated = false;
        for (size_t c = 0; c < sizeof(e.name); c++) {
            if (e.name[c] == '\0') {
                terminated = true;
                break;
            }
        }
        if (!terminated) {
            g_mounted = false;
            return;
        }
    }

    for (uint64_t i = 0; i < g_boot_header->file_count; i++)
        normalize_boot_entry_name(g_boot_entries[i].name);
}

bool unifs_is_mounted()
{
    return g_mounted;
}

uint64_t unifs_get_total_size()
{
    uint64_t flags = spinlock_acquire_irqsave(&g_ram_lock);
    uint64_t total = 0;
    if (g_mounted) {
        for (uint64_t i = 0; i < g_boot_header->file_count; i++)
            total += g_boot_entries[i].size;
    }
    for (auto &file : g_ram_files) {
        if (file.used)
            total += file.size;
    }
    spinlock_release_irqrestore(&g_ram_lock, flags);
    return total;
}

uint64_t unifs_get_boot_file_count()
{
    return g_mounted ? g_boot_header->file_count : 0;
}

uint64_t unifs_max_file_size()
{
    return MAX_FILE_SIZE;
}
