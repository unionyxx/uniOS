#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

// Recursive commands share these operations. Paths are checked rather than
// silently truncated, and recursion is bounded for the 32 KiB user stack.
static bool path_too_long(void)
{
    errno = ENAMETOOLONG;
    return false;
}

bool cu_path_base(char *out, size_t capacity, const char *path)
{
    const size_t length = strlen(path);
    size_t end = length;
    while (end > 1 && path[end - 1] == '/')
        end--;
    if (end == 1 && path[0] == '/') {
        if (capacity < 2)
            return path_too_long();
        out[0] = '/';
        out[1] = '\0';
        return true;
    }

    size_t start = end;
    while (start > 0 && path[start - 1] != '/')
        start--;
    const size_t size = end - start;
    if (size + 1 > capacity)
        return path_too_long();
    memcpy(out, path + start, size);
    out[size] = '\0';
    return true;
}

bool cu_path_join(char *out, size_t capacity, const char *base, const char *name)
{
    size_t base_length = strlen(base);
    while (base_length > 1 && base[base_length - 1] == '/')
        base_length--;
    const size_t name_length = strlen(name);
    const bool root = base_length == 1 && base[0] == '/';
    const size_t separator = !root && base_length != 0 ? 1u : 0u;
    if (base_length + separator + name_length + 1 > capacity)
        return path_too_long();

    memcpy(out, base, base_length);
    size_t offset = base_length;
    if (separator)
        out[offset++] = '/';
    memcpy(out + offset, name, name_length);
    out[offset + name_length] = '\0';
    return true;
}

bool cu_path_normalize(char *out, size_t capacity, const char *path)
{
    char cwd[CU_PATH_MAX];
    const size_t path_length = strlen(path);
    const bool absolute = path[0] == '/';
    size_t base_length = 0;
    if (!absolute) {
        if (!getcwd(cwd, sizeof(cwd)))
            return false;
        base_length = strlen(cwd);
    }

    char *input = cu_alloc(base_length + path_length + 2);
    if (absolute) {
        memcpy(input, path, path_length + 1);
    } else {
        memcpy(input, cwd, base_length);
        input[base_length] = '/';
        memcpy(input + base_length + 1, path, path_length + 1);
    }

    if (capacity < 2) {
        free(input);
        return path_too_long();
    }
    size_t used = 1;
    out[0] = '/';
    out[1] = '\0';
    const char *cursor = input;
    while (*cursor) {
        while (*cursor == '/')
            cursor++;
        const char *component = cursor;
        while (*cursor && *cursor != '/')
            cursor++;
        const size_t length = (size_t)(cursor - component);
        if (length == 0 || (length == 1 && component[0] == '.'))
            continue;
        if (length == 2 && component[0] == '.' && component[1] == '.') {
            while (used > 1 && out[used - 1] != '/')
                used--;
            if (used > 1)
                used--;
            out[used] = '\0';
            continue;
        }
        const size_t separator = used > 1 ? 1u : 0u;
        if (used + separator + length + 1 > capacity) {
            free(input);
            return path_too_long();
        }
        if (separator)
            out[used++] = '/';
        memcpy(out + used, component, length);
        used += length;
        out[used] = '\0';
    }
    free(input);
    return true;
}

bool cu_path_within(const char *child, const char *parent)
{
    char normalized_child[CU_PATH_MAX] = {0};
    char normalized_parent[CU_PATH_MAX] = {0};
    if (!cu_path_normalize(normalized_child, sizeof(normalized_child), child) ||
        !cu_path_normalize(normalized_parent, sizeof(normalized_parent), parent))
        return false;
    if (strcmp(normalized_parent, "/") == 0)
        return true;
    const size_t length = strlen(normalized_parent);
    return strncmp(normalized_child, normalized_parent, length) == 0 &&
           (normalized_child[length] == '/' || normalized_child[length] == '\0');
}

static bool system_data_path(const char *path)
{
    return (strncmp(path, "/data", 5) == 0 && (path[5] == '/' || path[5] == '\0')) ||
           (strncmp(path, "/Users", 6) == 0 && (path[6] == '/' || path[6] == '\0'));
}

static bool fat_same_volume(const char *a_path, const char *b_path)
{
    char a[CU_PATH_MAX] = {0};
    char b[CU_PATH_MAX] = {0};
    if (!cu_path_normalize(a, sizeof(a), a_path) || !cu_path_normalize(b, sizeof(b), b_path))
        return false;
    // /Users aliases /data/Users on the system-data filesystem. Other FAT
    // volumes are distinguished by their component below /Volumes.
    if (system_data_path(a) && system_data_path(b))
        return true;
    static const char prefix[] = "/Volumes/";
    if (strncmp(a, prefix, sizeof(prefix) - 1) != 0 || strncmp(b, prefix, sizeof(prefix) - 1) != 0)
        return false;
    const char *a_name = a + sizeof(prefix) - 1;
    const char *b_name = b + sizeof(prefix) - 1;
    const char *a_end = strchr(a_name, '/');
    const char *b_end = strchr(b_name, '/');
    const size_t a_length = a_end ? (size_t)(a_end - a_name) : strlen(a_name);
    const size_t b_length = b_end ? (size_t)(b_end - b_name) : strlen(b_name);
    return a_length == b_length && memcmp(a_name, b_name, a_length) == 0;
}

bool cu_same_file(const char *a_path, const char *b_path, const struct stat *a, const struct stat *b)
{
    char normalized_a[CU_PATH_MAX] = {0};
    char normalized_b[CU_PATH_MAX] = {0};
    if (cu_path_normalize(normalized_a, sizeof(normalized_a), a_path) &&
        cu_path_normalize(normalized_b, sizeof(normalized_b), b_path) && strcmp(normalized_a, normalized_b) == 0)
        return true;
    if (a->st_dev != b->st_dev || a->st_ino != b->st_ino || a->st_ino == 0)
        return false;
    // FAT empty files share inode zero, and equal cluster numbers on separate
    // volumes are unrelated. Neither is a valid same-file proof by itself.
    if (a->st_dev == 0xFD32)
        return fat_same_volume(a_path, b_path);
    return true;
}

bool cu_target_path(char *out, size_t capacity, const char *source, const char *target, bool target_directory)
{
    if (target_directory) {
        char base[CU_PATH_MAX];
        return cu_path_base(base, sizeof(base), source) && cu_path_join(out, capacity, target, base);
    }
    const size_t length = strlen(target);
    if (length + 1 > capacity)
        return path_too_long();
    memcpy(out, target, length + 1);
    return true;
}

static bool identical_error(const char *source, const char *destination)
{
    cu_error("%s and %s are the same file", source, destination);
    return false;
}

static bool preserve_attributes(int fd, const char *destination, const struct stat *source)
{
    if (fchmod(fd, source->st_mode & 07777) != 0) {
        cu_fail(destination);
        return false;
    }
    const struct timespec times[2] = {source->st_atim, source->st_mtim};
    if (futimens(fd, times) != 0) {
        cu_fail(destination);
        return false;
    }
    return true;
}

static bool preserve_directory_attributes(const char *destination, const struct stat *source)
{
    if (chmod(destination, source->st_mode & 07777) != 0) {
        cu_fail(destination);
        return false;
    }
    const struct timespec times[2] = {source->st_atim, source->st_mtim};
    if (utimensat(AT_FDCWD, destination, times, 0) != 0) {
        cu_fail(destination);
        return false;
    }
    return true;
}

static bool copy_file(const char *source, const char *destination, bool preserve, bool force)
{
    const int input = open(source, O_RDONLY);
    if (input < 0) {
        cu_fail(source);
        return false;
    }

    struct stat info;
    if (fstat(input, &info) != 0) {
        cu_fail(source);
        close(input);
        return false;
    }
    if (!S_ISREG(info.st_mode)) {
        errno = EINVAL;
        cu_error("%s: not a regular file", source);
        close(input);
        return false;
    }

    struct stat destination_info;
    const bool existed = stat(destination, &destination_info) == 0;
    if (existed && cu_same_file(source, destination, &info, &destination_info)) {
        close(input);
        return identical_error(source, destination);
    }
    if (!existed && errno != ENOENT) {
        cu_fail(destination);
        close(input);
        return false;
    }

    int output = open(destination, O_WRONLY | O_CREAT | O_TRUNC, info.st_mode & 0777);
    if (output < 0 && force) {
        const int saved = errno;
        if (unlink(destination) == 0)
            output = open(destination, O_WRONLY | O_CREAT | O_TRUNC, info.st_mode & 0777);
        else
            errno = saved;
    }
    if (output < 0) {
        cu_fail(destination);
        close(input);
        return false;
    }

    bool ok = true;
    const CuCopyResult copied = cu_copy(output, input);
    if (copied != CU_COPY_OK) {
        cu_fail(copied == CU_COPY_READ_FAILED ? source : destination);
        ok = false;
    }
    if (ok && preserve && !preserve_attributes(output, destination, &info))
        ok = false;
    if (close(output) != 0) {
        if (ok)
            cu_fail(destination);
        ok = false;
    }
    close(input);
    if (!ok && !existed)
        unlink(destination);
    return ok;
}

static bool copy_symlink(const char *source, const char *destination, bool preserve, bool force,
                         const struct stat *info)
{
    char target[CU_PATH_MAX + 1];
    const ssize_t length = readlink(source, target, CU_PATH_MAX);
    if (length < 0) {
        cu_fail(source);
        return false;
    }
    if (length == CU_PATH_MAX) {
        errno = ENAMETOOLONG;
        cu_fail(source);
        return false;
    }
    target[length] = '\0';

    struct stat destination_info;
    const bool existed = lstat(destination, &destination_info) == 0;
    if (existed && cu_same_file(source, destination, info, &destination_info))
        return identical_error(source, destination);
    if (!existed && errno != ENOENT) {
        cu_fail(destination);
        return false;
    }
    if (force && !cu_remove_entry(destination, false, true, 0))
        return false;
    if (symlink(target, destination) != 0) {
        cu_fail(destination);
        return false;
    }
    if (preserve) {
        const struct timespec times[2] = {info->st_atim, info->st_mtim};
        if (utimensat(AT_FDCWD, destination, times, AT_SYMLINK_NOFOLLOW) != 0) {
            cu_fail(destination);
            unlink(destination);
            return false;
        }
    }
    return true;
}

static bool copy_entry(const char *source, const char *destination, bool preserve, bool force, bool nofollow,
                       unsigned int depth);

static bool copy_directory(const char *source, const char *destination, bool preserve, bool force, bool nofollow,
                           unsigned int depth)
{
    if (depth > CU_TREE_MAX_DEPTH) {
        errno = ELOOP;
        cu_fail(source);
        return false;
    }
    if (cu_path_within(destination, source)) {
        errno = EINVAL;
        cu_error("cannot copy %s into itself", source);
        return false;
    }

    struct stat info;
    if (stat(source, &info) != 0) {
        cu_fail(source);
        return false;
    }
    DIR *dir = opendir(source);
    if (!dir) {
        cu_fail(source);
        return false;
    }

    struct stat destination_info;
    const bool existed = stat(destination, &destination_info) == 0;
    if (existed && cu_same_file(source, destination, &info, &destination_info)) {
        closedir(dir);
        return identical_error(source, destination);
    }
    if (existed && !S_ISDIR(destination_info.st_mode)) {
        errno = ENOTDIR;
        cu_fail(destination);
        closedir(dir);
        return false;
    }
    if (!existed && errno != ENOENT) {
        cu_fail(destination);
        closedir(dir);
        return false;
    }
    if (!existed && mkdir(destination, info.st_mode & 0777) != 0) {
        cu_fail(destination);
        closedir(dir);
        return false;
    }

    bool ok = true;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0) {
                cu_fail(source);
                ok = false;
            }
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        char child_source[CU_PATH_MAX];
        char child_destination[CU_PATH_MAX];
        if (!cu_path_join(child_source, sizeof(child_source), source, entry->d_name) ||
            !cu_path_join(child_destination, sizeof(child_destination), destination, entry->d_name)) {
            cu_fail(entry->d_name);
            ok = false;
            continue;
        }
        if (!copy_entry(child_source, child_destination, preserve, force, nofollow, depth + 1))
            ok = false;
    }
    if (closedir(dir) != 0) {
        cu_fail(source);
        ok = false;
    }
    if (ok && preserve && !preserve_directory_attributes(destination, &info))
        ok = false;
    return ok;
}

static bool copy_entry(const char *source, const char *destination, bool preserve, bool force, bool nofollow,
                       unsigned int depth)
{
    struct stat info;
    if ((nofollow ? lstat(source, &info) : stat(source, &info)) != 0) {
        cu_fail(source);
        return false;
    }
    if (nofollow && S_ISLNK(info.st_mode))
        return copy_symlink(source, destination, preserve, force, &info);
    if (S_ISDIR(info.st_mode))
        return copy_directory(source, destination, preserve, force, nofollow, depth);
    if (S_ISREG(info.st_mode))
        return copy_file(source, destination, preserve, force);
    errno = EINVAL;
    cu_error("%s: unsupported file type", source);
    return false;
}

bool cu_copy_entry(const char *source, const char *destination, bool preserve, bool force, unsigned int depth)
{
    return copy_entry(source, destination, preserve, force, false, depth);
}

// mv preserves link objects throughout its cross-volume fallback. cp keeps
// its existing dereferencing behavior through cu_copy_entry above.
bool cu_move_entry(const char *source, const char *destination, bool preserve, bool force, unsigned int depth)
{
    return copy_entry(source, destination, preserve, force, true, depth);
}

bool cu_remove_entry(const char *path, bool recursive, bool force, unsigned int depth)
{
    struct stat info;
    if (lstat(path, &info) != 0) {
        if (force && errno == ENOENT)
            return true;
        cu_fail(path);
        return false;
    }
    if (!S_ISDIR(info.st_mode)) {
        if (unlink(path) == 0)
            return true;
        if (force && errno == ENOENT)
            return true;
        cu_fail(path);
        return false;
    }
    if (!recursive) {
        errno = EISDIR;
        cu_fail(path);
        return false;
    }
    if (depth > CU_TREE_MAX_DEPTH) {
        errno = ELOOP;
        cu_fail(path);
        return false;
    }

    struct stat root;
    if (stat("/", &root) == 0 && cu_same_file(path, "/", &info, &root)) {
        errno = EBUSY;
        cu_fail(path);
        return false;
    }

    DIR *dir = opendir(path);
    if (!dir) {
        cu_fail(path);
        return false;
    }

    // Directory positions compact when entries are deleted. Take a snapshot
    // before the first unlink so a refill cannot skip the next child.
    char **names = NULL;
    size_t count = 0;
    size_t capacity = 0;
    bool ok = true;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0) {
                cu_fail(path);
                ok = false;
            }
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        if (count == capacity) {
            const size_t grown_capacity = capacity ? capacity * 2 : 16;
            char **grown = realloc(names, grown_capacity * sizeof(*names));
            if (!grown) {
                cu_fail(path);
                ok = false;
                break;
            }
            names = grown;
            capacity = grown_capacity;
        }
        names[count] = strdup(entry->d_name);
        if (!names[count]) {
            cu_fail(path);
            ok = false;
            break;
        }
        count++;
    }
    if (closedir(dir) != 0) {
        cu_fail(path);
        ok = false;
    }
    if (!ok) {
        for (size_t i = 0; i < count; i++)
            free(names[i]);
        free(names);
        return false;
    }

    for (size_t i = 0; i < count; i++) {
        char child[CU_PATH_MAX];
        if (!cu_path_join(child, sizeof(child), path, names[i])) {
            cu_fail(names[i]);
            ok = false;
            free(names[i]);
            continue;
        }
        if (!cu_remove_entry(child, true, force, depth + 1))
            ok = false;
        free(names[i]);
    }
    free(names);
    if (!ok)
        return false;
    if (rmdir(path) == 0 || (force && errno == ENOENT))
        return true;
    cu_fail(path);
    return false;
}

bool cu_apply_tree(const char *path, bool recursive, unsigned int depth, CuPathAction action, void *context)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        cu_fail(path);
        return false;
    }
    bool ok = action(path, context);
    if (!S_ISDIR(info.st_mode) || !recursive)
        return ok;
    if (depth > CU_TREE_MAX_DEPTH) {
        errno = ELOOP;
        cu_fail(path);
        return false;
    }

    DIR *dir = opendir(path);
    if (!dir) {
        cu_fail(path);
        return false;
    }
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0) {
                cu_fail(path);
                ok = false;
            }
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[CU_PATH_MAX];
        if (!cu_path_join(child, sizeof(child), path, entry->d_name)) {
            cu_fail(entry->d_name);
            ok = false;
            continue;
        }
        if (!cu_apply_tree(child, true, depth + 1, action, context))
            ok = false;
    }
    if (closedir(dir) != 0) {
        cu_fail(path);
        ok = false;
    }
    return ok;
}
