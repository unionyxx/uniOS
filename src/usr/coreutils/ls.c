#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-aAdFlSrt] [file ...]";

typedef struct
{
    bool all;
    bool almost_all;
    bool directory_only;
    bool classify;
    bool long_format;
    bool by_size;
    bool by_time;
    bool reverse;
} LsOptions;

typedef struct
{
    char name[256];
    char link_target[256];
    struct stat info;
} LsEntry;

typedef struct
{
    LsEntry *items;
    size_t count;
    size_t capacity;
    CuBuf out;
} LsEntries;

static LsOptions g_options;

static void read_link_target(const char *path, char target[256])
{
    const ssize_t length = readlink(path, target, 255);
    target[length > 0 ? length : 0] = '\0';
}

static int operand_stat(const char *path, struct stat *info)
{
    return (g_options.long_format || g_options.classify) ? lstat(path, info) : stat(path, info);
}

static char file_type(mode_t mode)
{
    if (S_ISDIR(mode))
        return 'd';
    if (S_ISSOCK(mode))
        return 's';
    if (S_ISCHR(mode))
        return 'c';
    if (S_ISBLK(mode))
        return 'b';
    if (S_ISFIFO(mode))
        return 'p';
    if (S_ISLNK(mode))
        return 'l';
    return '-';
}

static void mode_text(mode_t mode, char text[11])
{
    text[0] = file_type(mode);
    static const mode_t bits[9] = {S_IRUSR, S_IWUSR, S_IXUSR, S_IRGRP, S_IWGRP, S_IXGRP, S_IROTH, S_IWOTH, S_IXOTH};
    static const char kinds[3] = {'r', 'w', 'x'};
    for (size_t i = 0; i < 9; i++)
        text[i + 1] = (mode & bits[i]) ? kinds[i % 3] : '-';
    if (mode & S_ISUID)
        text[3] = (mode & S_IXUSR) ? 's' : 'S';
    if (mode & S_ISGID)
        text[6] = (mode & S_IXGRP) ? 's' : 'S';
    if (mode & S_ISVTX)
        text[9] = (mode & S_IXOTH) ? 't' : 'T';
    text[10] = '\0';
}

static void append_name(LsEntries *entries, const char *name, const char *full_path, const struct stat *info)
{
    if (entries->count == entries->capacity) {
        const size_t capacity = entries->capacity ? entries->capacity * 2 : 32;
        if (capacity < entries->capacity || capacity > SIZE_MAX / sizeof(*entries->items)) {
            cu_error("out of memory");
            exit(1);
        }
        LsEntry *grown = realloc(entries->items, capacity * sizeof(*entries->items));
        if (!grown) {
            cu_error("out of memory");
            exit(1);
        }
        entries->items = grown;
        entries->capacity = capacity;
    }
    LsEntry *entry = &entries->items[entries->count++];
    strlcpy(entry->name, name, sizeof(entry->name));
    entry->link_target[0] = '\0';
    if (S_ISLNK(info->st_mode))
        read_link_target(full_path, entry->link_target);
    entry->info = *info;
}

static int entry_compare(const void *a, const void *b)
{
    const LsEntry *left = a;
    const LsEntry *right = b;
    int result = 0;
    if (g_options.by_size) {
        if (left->info.st_size != right->info.st_size)
            result = left->info.st_size > right->info.st_size ? -1 : 1;
    } else if (g_options.by_time) {
        if (left->info.st_mtime != right->info.st_mtime)
            result = left->info.st_mtime > right->info.st_mtime ? -1 : 1;
    }
    if (result == 0)
        result = strcmp(left->name, right->name);
    return g_options.reverse ? -result : result;
}

static void append_indicator(LsEntries *entries, const LsEntry *entry)
{
    if (!g_options.classify)
        return;
    if (S_ISDIR(entry->info.st_mode))
        cu_buf_putc(&entries->out, '/');
    else if (S_ISSOCK(entry->info.st_mode))
        cu_buf_putc(&entries->out, '=');
    else if (S_ISFIFO(entry->info.st_mode))
        cu_buf_putc(&entries->out, '|');
    else if (S_ISLNK(entry->info.st_mode))
        cu_buf_putc(&entries->out, '@');
    else if (S_ISREG(entry->info.st_mode) && (entry->info.st_mode & 0111))
        cu_buf_putc(&entries->out, '*');
}

static void append_long(LsEntries *entries, const LsEntry *entry)
{
    char mode[11];
    mode_text(entry->info.st_mode, mode);
    cu_buf_puts(&entries->out, mode);
    cu_buf_putc(&entries->out, ' ');
    cu_buf_put_u64(&entries->out, entry->info.st_nlink);
    cu_buf_putc(&entries->out, ' ');

    struct passwd *owner = getpwuid(entry->info.st_uid);
    struct group *group = getgrgid(entry->info.st_gid);
    if (owner)
        cu_buf_puts(&entries->out, owner->pw_name);
    else
        cu_buf_put_u64(&entries->out, entry->info.st_uid);
    cu_buf_putc(&entries->out, ' ');
    if (group)
        cu_buf_puts(&entries->out, group->gr_name);
    else
        cu_buf_put_u64(&entries->out, entry->info.st_gid);
    cu_buf_putc(&entries->out, ' ');
    cu_buf_put_i64(&entries->out, entry->info.st_size);
    cu_buf_putc(&entries->out, ' ');

    struct tm broken;
    const time_t stamp = entry->info.st_mtime;
    const time_t now = time(NULL);
    const bool recent = stamp <= now + 180 * 86400 && stamp >= now - 180 * 86400;
    localtime_r(&stamp, &broken);
    char date[32];
    strftime(date, sizeof(date), recent ? "%b %e %H:%M" : "%b %e  %Y", &broken);
    cu_buf_puts(&entries->out, date);
    cu_buf_putc(&entries->out, ' ');
}

static void append_entry(LsEntries *entries, const LsEntry *entry)
{
    if (g_options.long_format)
        append_long(entries, entry);
    cu_buf_puts(&entries->out, entry->name);
    append_indicator(entries, entry);
    if (g_options.long_format && S_ISLNK(entry->info.st_mode)) {
        cu_buf_puts(&entries->out, " -> ");
        cu_buf_puts(&entries->out, entry->link_target);
    }
    cu_buf_putc(&entries->out, '\n');
}

static bool list_file(const char *path, LsEntries *entries)
{
    struct stat info;
    if (lstat(path, &info) != 0) {
        cu_fail(path);
        return false;
    }
    LsEntry entry;
    strlcpy(entry.name, path, sizeof(entry.name));
    entry.link_target[0] = '\0';
    if (S_ISLNK(info.st_mode))
        read_link_target(path, entry.link_target);
    entry.info = info;
    append_entry(entries, &entry);
    return true;
}

static bool list_directory(const char *path, LsEntries *entries)
{
    DIR *dir = opendir(path);
    if (!dir) {
        cu_fail(path);
        return false;
    }
    bool ok = true;
    if (g_options.all) {
        struct stat info;
        if (stat(path, &info) == 0)
            append_name(entries, ".", path, &info);
        char parent[CU_PATH_MAX];
        if (cu_path_join(parent, sizeof(parent), path, "..") && stat(parent, &info) == 0)
            append_name(entries, "..", parent, &info);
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
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        } else if (!g_options.all && !g_options.almost_all && entry->d_name[0] == '.') {
            continue;
        }

        char full[CU_PATH_MAX];
        if (!cu_path_join(full, sizeof(full), path, entry->d_name)) {
            cu_fail(entry->d_name);
            ok = false;
            continue;
        }
        struct stat info;
        if (lstat(full, &info) != 0) {
            cu_fail(full);
            ok = false;
            continue;
        }
        append_name(entries, entry->d_name, full, &info);
    }
    if (closedir(dir) != 0) {
        cu_fail(path);
        ok = false;
    }

    if (entries->count > 1)
        qsort(entries->items, entries->count, sizeof(*entries->items), entry_compare);
    if (g_options.long_format) {
        uint64_t total = 0;
        for (size_t i = 0; i < entries->count; i++)
            total += entries->items[i].info.st_blocks > 0 ? (uint64_t)entries->items[i].info.st_blocks : 0;
        cu_buf_puts(&entries->out, "total ");
        cu_buf_put_u64(&entries->out, total);
        cu_buf_putc(&entries->out, '\n');
    }
    for (size_t i = 0; i < entries->count; i++)
        append_entry(entries, &entries->items[i]);
    return ok;
}

COREUTIL_COMMAND(ls)
{
    g_options = (LsOptions){0};
    int option;
    while ((option = cu_getopt(argc, argv, "aAdFlSrt", synopsis)) != -1) {
        if (option == 'a') {
            g_options.all = true;
            g_options.almost_all = false;
        } else if (option == 'A') {
            g_options.almost_all = true;
            g_options.all = false;
        } else if (option == 'd')
            g_options.directory_only = true;
        else if (option == 'F')
            g_options.classify = true;
        else if (option == 'l')
            g_options.long_format = true;
        else if (option == 'S') {
            g_options.by_size = true;
            g_options.by_time = false;
        } else if (option == 't') {
            g_options.by_time = true;
            g_options.by_size = false;
        } else
            g_options.reverse = true;
    }
    if (optind == argc) {
        LsEntries entries = {0};
        const bool ok = g_options.directory_only ? list_file(".", &entries) : list_directory(".", &entries);
        if (cu_write_all(STDOUT_FILENO, entries.out.data, entries.out.size) != CU_COPY_OK) {
            cu_fail("stdout");
            free(entries.out.data);
            free(entries.items);
            return 1;
        }
        free(entries.out.data);
        free(entries.items);
        return ok ? 0 : 1;
    }

    int status = 0;
    bool wrote = false;
    const int operands = argc - optind;
    for (int i = optind; i < argc; i++) {
        struct stat info;
        if (operand_stat(argv[i], &info) != 0) {
            cu_fail(argv[i]);
            status = 1;
            continue;
        }
        if (S_ISDIR(info.st_mode) && !g_options.directory_only)
            continue;
        LsEntries entries = {0};
        if (!list_file(argv[i], &entries))
            status = 1;
        if (cu_write_all(STDOUT_FILENO, entries.out.data, entries.out.size) != CU_COPY_OK) {
            cu_fail("stdout");
            status = 1;
        }
        wrote = wrote || entries.out.size != 0;
        free(entries.out.data);
        free(entries.items);
    }
    for (int i = optind; i < argc; i++) {
        struct stat info;
        if (operand_stat(argv[i], &info) != 0 || !S_ISDIR(info.st_mode) || g_options.directory_only)
            continue;
        if (wrote && cu_write_all(STDOUT_FILENO, "\n", 1) != CU_COPY_OK) {
            cu_fail("stdout");
            status = 1;
        }
        if (operands > 1) {
            CuBuf header = {NULL, 0, 0};
            cu_buf_puts(&header, argv[i]);
            cu_buf_puts(&header, ":\n");
            if (cu_write_all(STDOUT_FILENO, header.data, header.size) != CU_COPY_OK) {
                cu_fail("stdout");
                status = 1;
            }
            free(header.data);
        }
        LsEntries entries = {0};
        if (!list_directory(argv[i], &entries))
            status = 1;
        if (cu_write_all(STDOUT_FILENO, entries.out.data, entries.out.size) != CU_COPY_OK) {
            cu_fail("stdout");
            status = 1;
        }
        wrote = wrote || entries.out.size != 0 || operands > 1;
        free(entries.out.data);
        free(entries.items);
    }
    return status;
}
