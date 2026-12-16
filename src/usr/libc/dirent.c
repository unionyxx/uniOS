#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <uapi/fcntl.h>
#include <unistd.h>

struct DIR
{
    int fd;
    size_t filled;  // valid bytes in buf
    size_t offset;  // read position in buf
    char buf[8192]; // struct dirent records (8-byte aligned)
};

DIR *opendir(const char *name)
{
    int fd = open(name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return NULL;

    DIR *dir = (DIR *)malloc(sizeof(DIR));
    if (!dir) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    dir->fd = fd;
    dir->filled = 0;
    dir->offset = 0;
    return dir;
}

DIR *fdopendir(int fd)
{
    DIR *dir = (DIR *)malloc(sizeof(DIR));
    if (!dir) {
        errno = ENOMEM;
        return NULL;
    }
    dir->fd = fd;
    dir->filled = 0;
    dir->offset = 0;
    return dir;
}

struct dirent *readdir(DIR *dir)
{
    if (!dir) {
        errno = EFAULT;
        return NULL;
    }

    while (true) {
        if (dir->offset < dir->filled) {
            struct dirent *entry = (struct dirent *)(dir->buf + dir->offset);
            if (entry->d_reclen < offsetof(struct dirent, d_name) + 1 || dir->offset + entry->d_reclen > dir->filled) {
                errno = EIO; // malformed record
                return NULL;
            }
            dir->offset += entry->d_reclen;
            return entry;
        }

        dir->offset = 0;
        ssize_t n = getdents64(dir->fd, dir->buf, sizeof(dir->buf));
        if (n <= 0) {
            dir->filled = 0;
            return NULL; // end of directory, or an error (errno is set)
        }
        dir->filled = (size_t)n;
    }
}

// The directory position is the kernel's entry index.
long telldir(DIR *dir)
{
    if (!dir)
        return -1;
    return (long)lseek(dir->fd, 0, SEEK_CUR);
}

void seekdir(DIR *dir, long loc)
{
    if (!dir || loc < 0)
        return;
    lseek(dir->fd, loc, SEEK_SET);
    dir->filled = 0;
    dir->offset = 0;
}

void rewinddir(DIR *dir)
{
    seekdir(dir, 0);
}

int closedir(DIR *dir)
{
    if (!dir)
        return -1;
    int fd = dir->fd;
    free(dir);
    return close(fd);
}

int dirfd(DIR *dir)
{
    return dir ? dir->fd : -1;
}
