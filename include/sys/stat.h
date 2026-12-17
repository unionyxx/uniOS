#pragma once
#include <sys/types.h>
#include <uapi/fcntl.h>
#include <uapi/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

int stat(const char *path, struct stat *buf);
int lstat(const char *path, struct stat *buf);
int fstat(int fd, struct stat *buf);
int mkdir(const char *pathname, mode_t mode);
mode_t umask(mode_t mask);

// Attribute changes reach the filesystem, which stores what it can. FAT32
// keeps only whether an entry is read-only and its times, so it accepts
// modes 0555 and 0755; the RAM filesystem derives a file's mode from its
// content and keeps times only for files written into it. A mode an owner
// cannot represent is refused with EPERM, and a file of the read-only boot
// image fails with EROFS.
int chmod(const char *path, mode_t mode);
int fchmod(int fd, mode_t mode);
// Only root may change an owner, and every file is owned by root and by the
// root group, so no other owner can be requested. -1 leaves a field alone.
int chown(const char *path, uid_t owner, gid_t group);
int fchown(int fd, uid_t owner, gid_t group);
// There are no symbolic links: this is chown.
int lchown(const char *path, uid_t owner, gid_t group);
// Sets the access and the modification time. A NULL `times` means now for
// both; a tv_nsec of UTIME_NOW means now and UTIME_OMIT leaves that time alone.
// `dirfd` must be AT_FDCWD and `flags` may be AT_SYMLINK_NOFOLLOW.
int utimensat(int dirfd, const char *path, const struct timespec times[2], int flags);
int futimens(int fd, const struct timespec times[2]);

#ifdef __cplusplus
}
#endif
