#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-p] [-m mode] directory ...";

static bool parse_mode(const char *text, mode_t *out)
{
    if (*text == '\0')
        return false;
    unsigned int mode = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '7')
            return false;
        mode = mode * 8 + (unsigned int)(*text - '0');
        if (mode > 07777)
            return false;
    }
    *out = (mode_t)mode;
    return true;
}

static bool existing_directory(const char *path)
{
    struct stat info;
    if (stat(path, &info) == 0) {
        if (S_ISDIR(info.st_mode))
            return true;
        errno = ENOTDIR;
    }
    return false;
}

static bool make_directory(const char *path, mode_t mode, bool parents)
{
    if (path[0] == '\0') {
        errno = ENOENT;
        cu_fail(path);
        return false;
    }
    if (!parents) {
        if (mkdir(path, mode) == 0)
            return true;
        cu_fail(path);
        return false;
    }

    char partial[CU_PATH_MAX];
    size_t length = strlen(path);
    if (length >= sizeof(partial)) {
        errno = ENAMETOOLONG;
        cu_fail(path);
        return false;
    }
    memcpy(partial, path, length + 1);
    while (length > 1 && partial[length - 1] == '/')
        partial[--length] = '\0';

    // Each prefix already has its separators. The final component uses the
    // requested mode; missing parents use 0777, both subject to the umask.
    for (char *p = partial + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(partial, 0777) != 0 && (errno != EEXIST || !existing_directory(partial))) {
            cu_fail(path);
            return false;
        }
        *p = '/';
    }
    if (mkdir(partial, mode) == 0)
        return true;
    if (errno == EEXIST && existing_directory(partial))
        return true;
    cu_fail(path);
    return false;
}

COREUTIL_COMMAND(mkdir)
{
    bool parents = false;
    mode_t mode = 0777;
    int option;
    while ((option = cu_getopt(argc, argv, "pm:", synopsis)) != -1) {
        if (option == 'p')
            parents = true;
        else if (!parse_mode(optarg, &mode))
            cu_bad_number("mode", optarg);
    }
    if (optind == argc)
        cu_usage(synopsis);

    int status = 0;
    for (int i = optind; i < argc; i++) {
        if (!make_directory(argv[i], mode, parents))
            status = 1;
    }
    return status;
}
