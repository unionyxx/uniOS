#pragma once
#include <kernel/syscall.h>
#include <stddef.h>
#include <stdint.h>
#include <uapi/fs.h>
#include <uapi/statfs.h>

struct VNode;
struct FileDescriptor;

// One directory-stream entry.
struct VfsDirent
{
    uint64_t ino;
    uint8_t type; // DT_* (uapi/stat.h)
    char name[256];
};

// Which stored attributes a setattr call changes. UTIME_NOW and UTIME_OMIT
// are resolved by the VFS before the filesystem sees the attributes.
enum VfsAttrMask : uint32_t
{
    VFS_ATTR_MODE = 1u << 0,
    VFS_ATTR_ATIME = 1u << 1,
    VFS_ATTR_MTIME = 1u << 2,
};

struct VfsAttrs
{
    uint32_t mode; // permission bits, 07777
    int64_t atime; // seconds since the epoch
    int64_t mtime;
};

struct VNodeOps
{
    // Positioned I/O. `offset` is the file position the caller wants
    // (positioned stores, pread); stream devices ignore it and use their own
    // queue. `file` carries the open file's status flags (O_NONBLOCK...).
    int64_t (*read)(struct VNode *node, void *buf, uint64_t size, uint64_t offset, struct File *file);
    int64_t (*write)(struct VNode *node, const void *buf, uint64_t size, uint64_t offset, struct File *file);
    // Directory stream: fill entry `index` and return 0, -ENOENT past the end.
    int (*getdent)(struct VNode *node, uint64_t index, VfsDirent *out);
    // Readiness: OR the requested EPOLL* bits that hold now into *revents and
    // return 0. Nodes without poll are always readable and writable.
    int (*poll)(struct VNode *node, struct File *file, uint32_t events, uint32_t *revents);
    // Device control. `arg` is a user pointer (validated by the device) or a
    // plain integer, depending on the request. Returns 0 or -errno.
    int (*ioctl)(struct VNode *node, struct File *file, uint64_t cmd, uint64_t arg);
    struct VNode *(*lookup)(struct VNode *dir, const char *name);
    int (*create)(struct VNode *dir, const char *name);
    int (*mkdir)(struct VNode *dir, const char *name, mode_t mode);
    int (*unlink)(struct VNode *dir, const char *name);
    int (*rename)(struct VNode *old_dir, const char *old_name, struct VNode *new_dir, const char *new_name);
    // Create a hard link to a regular file and a symbolic link carrying text.
    int (*link)(struct VNode *old_dir, const char *old_name, struct VNode *new_dir, const char *new_name);
    int (*symlink)(struct VNode *dir, const char *name, const char *target);
    int (*readlink)(struct VNode *node, char *out, size_t capacity);
    int (*truncate)(struct VNode *node, uint64_t size);
    // Stores the attributes selected by `mask` and updates the node to match.
    // Returns 0 or -errno: -EPERM when the filesystem cannot represent a
    // requested value, -EROFS when it cannot be stored. A filesystem without
    // this operation has no stored attributes to change.
    int (*setattr)(struct VNode *node, const struct VfsAttrs *attrs, uint32_t mask);
    int (*sync)(struct VNode *node);
    void (*close)(struct VNode *node);
    int (*create_socket)(struct VNode *dir, const char *name, void *socket);
};

struct VNode
{
    uint64_t inode_id;
    uint64_t size;
    uint32_t uid;  // Owner UID
    uint32_t gid;  // Owner GID
    uint32_t mode; // S_IFMT type bits plus 07777 permission bits
    bool is_dir;   // mirrors S_ISDIR(mode)
    VNodeOps *ops;
    void *fs_data;
    uint64_t rdev;  // device id for S_IFCHR / S_IFBLK nodes
    uint64_t nlink; // hard link count
    int64_t atime;  // seconds since the epoch
    int64_t mtime;
    int64_t ctime;
    volatile uint32_t ref_count;
};

struct Mount
{
    char path[64];
    char source[64];
    VNode *root;
    uint32_t flags;
    struct Mount *next;
};

struct VfsMountInfo
{
    char path[64];
    char source[64];
    char fs_type[16];
    uint32_t flags;
};

#define VFS_MOUNT_FLAG_STORAGE_GUARDED 0x01u

extern VNodeOps fat32_file_ops;
extern VNodeOps fat32_dir_ops;
extern VNodeOps unifs_file_ops;
extern VNodeOps unifs_dir_ops;

// The kernel console device (stdin/stdout/stderr of every new process).
// Returns the shared console vnode with a reference taken.
[[nodiscard]] VNode *console_open_vnode();

// The wall-clock time in seconds, as filesystems timestamp with.
[[nodiscard]] int64_t vfs_now();

void vfs_init();
int vfs_mount(const char *path, VNode *root);
int vfs_mount_ex(const char *path, VNode *root, uint32_t flags, const char *source = nullptr);
void vfs_sync();
Mount *vfs_get_mounts();
// Copy one live mount record without retaining the mount lock or a vnode.
int vfs_get_mount_info(uint64_t index, VfsMountInfo *out);

// Path resolution helper: returns a VNode with ref_count incremented, or
// null with *err set to the errno. Caller must call vfs_close_vnode.
[[nodiscard]] VNode *vfs_lookup_vnode_ex(const char *path, int *err);
[[nodiscard]] VNode *vfs_lookup_vnode_ex_flags(const char *path, int *err, bool follow_final);
[[nodiscard]] VNode *vfs_lookup_vnode(const char *path);
int vfs_realpath(const char *path, char *out);
void vfs_close_vnode(VNode *node);
void vfs_resolve_relative_path(const char *cwd, const char *path, char *out);
[[nodiscard]] bool vfs_check_permission(const VNode *node, int mask);

// Helper to create a VNode (filesystem drivers will use this)
[[nodiscard]] VNode *vfs_create_vnode(uint64_t inode_id, uint64_t size, bool is_dir, VNodeOps *ops, void *fs_data);

// Fill a POSIX stat record from a vnode.
void vfs_fill_stat(const VNode *node, struct stat *out);
// Fill capacity information for the filesystem that owns a path.
int vfs_statfs(const char *path, struct statfs *out);
// Links and final-component lookup policy.
int vfs_link(const char *oldpath, const char *newpath);
int vfs_symlink(const char *target, const char *linkpath);
int vfs_lstat(const char *path, struct stat *out);
int vfs_readlink(const char *path, char *out, size_t capacity);

// ---- Open file descriptions and descriptors ------------------------------
//
// A File is the open file description shared by every descriptor of one open
// (dup, fork inheritance). References are counted: descriptors plus in-flight
// users. The fd helpers below take and drop references on behalf of callers.

[[nodiscard]] File *file_create(VNode *vnode, uint32_t flags); // takes one vnode reference
void file_ref(File *f);
void file_release(File *f); // last reference closes the vnode

// Install a reference to `f` into a process at the lowest free slot >=
// min_fd. Returns the descriptor or -EMFILE. Takes a reference on f.
int fd_install_in(Process *p, File *f, int min_fd, bool cloexec);
// Atomically install `count` references in the current process. On success
// `out` receives each new descriptor; on EMFILE the table is unchanged.
int fd_install_files(File *const *files, size_t count, int min_fd, bool cloexec, int *out);
int fd_install(File *f, int min_fd, bool cloexec); // current process
// Returns a referenced File for `fd`, or null. Caller calls file_release().
[[nodiscard]] File *fd_get(int fd);
// Duplicate oldfd into the lowest free slot >= min_fd (shared open file).
int fd_dup(int oldfd, int min_fd, bool cloexec);
int fd_close(int fd); // 0 or -EBADF
// exec: close every descriptor of `p` that is marked FD_CLOEXEC.
void fd_close_cloexec(Process *p);

// ---- fd-based operations on the current process --------------------------
// Every failure is -errno. The kernel-internal helpers (sound, kuser, ktests)
// use these directly; the syscall layer wraps them for user pointers.
int vfs_open(const char *path, int flags, mode_t mode = 0644);
int vfs_close(int fd);
int64_t vfs_read(int fd, void *buf, uint64_t size);
int64_t vfs_write(int fd, const void *buf, uint64_t size);
int64_t vfs_seek(int fd, int64_t offset, int whence);
int vfs_fstat(int fd, struct stat *out);

// File-based operations used by the syscall layer (position + flags live in
// the File, so every descriptor sharing it observes the same position).
int64_t vfs_file_read(File *file, void *buf, uint64_t size);
int64_t vfs_file_write(File *file, const void *buf, uint64_t size);
int64_t vfs_file_pread(File *file, void *buf, uint64_t size, int64_t offset);
int64_t vfs_file_pwrite(File *file, const void *buf, uint64_t size, int64_t offset);
int64_t vfs_file_truncate(File *file, uint64_t size);
int vfs_file_getdents(File *file, void *buf, size_t size); // bytes or -errno

// File-backed VM: each VMA belongs to a canonical mapped-file registration.
// Registrations include never-faulted mappings and exclude storage mutation.
// vfs_mmap_page returns a PMM physical address with one mapping reference
// owned by the caller, or 0 for EOF/unsupported/error. The caller drops that
// reference after installing or discarding the mapping.
[[nodiscard]] VNode *vfs_mapping_add(VNode *node);
void vfs_mapping_ref(VNode *canonical);
void vfs_mapping_close(VNode *canonical);
[[nodiscard]] bool vfs_file_has_mappings(const VNode *node);
bool vfs_mmap_supported(const VNode *node);
uint64_t vfs_mmap_page(VNode *node, uint64_t file_offset);
bool vfs_mmap_mark_dirty(VNode *node, uint64_t file_offset, uint64_t phys);

int vfs_file_poll(File *file, uint32_t events, uint32_t *revents);

// ---- Path operations ------------------------------------------------------
int vfs_stat(const char *path, struct stat *out);
int vfs_mkdir(const char *path, mode_t mode);
int vfs_create_socket(const char *path, mode_t mode, void *socket);
int vfs_unlink(const char *path);
int vfs_rmdir(const char *path);
int vfs_rename(const char *oldpath, const char *newpath);
// Attribute changes reach the filesystem, which stores what it can and
// refuses what it cannot represent (EPERM) or store (EROFS).
int vfs_chmod(const char *path, mode_t mode);
int vfs_fchmod(int fd, mode_t mode);
// No filesystem stores an owner: only root may call these, and only the
// owner every file already has can be requested.
int vfs_chown(const char *path, uid_t uid, gid_t gid);
int vfs_fchown(int fd, uid_t uid, gid_t gid);
int vfs_access(const char *path, int mode);
int vfs_truncate(const char *path, uint64_t length);
// `times` holds the access and modification times; a nanosecond field of
// UTIME_NOW or UTIME_OMIT selects that special case, and NULL means now for both.
// follow_final controls only the last path component, not intermediate links.
int vfs_utimens(const char *path, const struct timespec *times, bool follow_final);
int vfs_futimens(int fd, const struct timespec *times);
[[nodiscard]] bool is_file_open(const char *path);
[[nodiscard]] uint64_t vfs_next_device_id();
