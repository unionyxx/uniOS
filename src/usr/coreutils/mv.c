#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-f] source ... target";

bool cu_move_entry(const char *source, const char *destination, bool preserve, bool force, unsigned int depth);

static bool move_one(const char *source, const char *destination)
{
    struct stat source_info;
    if (lstat(source, &source_info) != 0) {
        cu_fail(source);
        return false;
    }
    struct stat root;
    if (stat("/", &root) == 0 && cu_same_file(source, "/", &source_info, &root)) {
        errno = EBUSY;
        cu_fail(source);
        return false;
    }

    struct stat destination_info;
    const bool destination_exists = lstat(destination, &destination_info) == 0;
    if (destination_exists && cu_same_file(source, destination, &source_info, &destination_info)) {
        cu_error("%s and %s are the same file", source, destination);
        return false;
    }
    if (S_ISDIR(source_info.st_mode) && cu_path_within(destination, source)) {
        errno = EINVAL;
        cu_error("cannot move %s into itself", source);
        return false;
    }

    if (rename(source, destination) == 0)
        return true;
    int saved = errno;

    // Cross-volume moves copy and remove. Backends that cannot rename a tree
    // or replace an entry use the same safe fallback, so a failed read never
    // leads to deleting the source.
    const bool replace_fallback = saved == EIO || saved == EEXIST || saved == EOPNOTSUPP;
    if (saved == EXDEV || replace_fallback) {
        // A directory can replace only an empty directory. File replacement is
        // handled by the copy itself; a non-empty target stays untouched.
        if (replace_fallback && S_ISDIR(source_info.st_mode) && destination_exists &&
            S_ISDIR(destination_info.st_mode) && rmdir(destination) != 0) {
            cu_fail(destination);
            return false;
        }
        if (!cu_move_entry(source, destination, true, true, 0))
            return false;
        if (!cu_remove_entry(source, true, false, 0))
            return false;
        return true;
    }

    errno = saved;
    cu_fail(source);
    return false;
}

COREUTIL_COMMAND(mv)
{
    int option;
    while ((option = cu_getopt(argc, argv, "f", synopsis)) != -1) {
        // mv already replaces destinations without prompting.
        (void)option;
    }
    const int sources = argc - optind - 1;
    if (sources < 1)
        cu_usage(synopsis);

    const char *target = argv[argc - 1];
    struct stat target_info;
    const bool target_directory = stat(target, &target_info) == 0 && S_ISDIR(target_info.st_mode);
    if (sources > 1 && !target_directory) {
        errno = ENOTDIR;
        cu_fail(target);
        return 1;
    }

    int status = 0;
    for (int i = 0; i < sources; i++) {
        const char *source = argv[optind + i];
        char destination[CU_PATH_MAX];
        if (!cu_target_path(destination, sizeof(destination), source, target, target_directory)) {
            cu_fail(target_directory ? source : target);
            status = 1;
            continue;
        }
        if (!move_one(source, destination))
            status = 1;
    }
    return status;
}
