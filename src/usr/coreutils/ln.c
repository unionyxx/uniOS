#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-sf] source ... target";

static bool same_path(const char *source, const char *destination)
{
    if (strcmp(source, destination) == 0)
        return true;
    char normalized_source[CU_PATH_MAX];
    char normalized_destination[CU_PATH_MAX];
    return cu_path_normalize(normalized_source, sizeof(normalized_source), source) &&
           cu_path_normalize(normalized_destination, sizeof(normalized_destination), destination) &&
           strcmp(normalized_source, normalized_destination) == 0;
}

static bool make_link(const char *source, const char *destination, bool symbolic, bool force)
{
    if (!force) {
        if ((symbolic ? symlink(source, destination) : link(source, destination)) == 0)
            return true;
        cu_fail(destination);
        return false;
    }
    if (same_path(source, destination)) {
        cu_error("%s and %s are the same file", source, destination);
        return false;
    }

    // Prove that the link can be created before removing a destination. The
    // sibling temporary name also keeps a hard link on the destination volume.
    static unsigned int sequence;
    char temporary[CU_PATH_MAX];
    int result;
    for (;;) {
        const int length =
            snprintf(temporary, sizeof(temporary), "%s.ln-%d-%u", destination, (int)getpid(), sequence++);
        if (length < 0 || (size_t)length >= sizeof(temporary)) {
            errno = ENAMETOOLONG;
            cu_fail(destination);
            return false;
        }
        result = symbolic ? symlink(source, temporary) : link(source, temporary);
        if (result == 0 || errno != EEXIST)
            break;
    }
    if (result != 0) {
        cu_fail(destination);
        return false;
    }

    if (rename(temporary, destination) == 0)
        return true;
    int saved = errno;

    // FAT cannot replace an existing entry with rename. The link already
    // exists, so only now is it safe to remove the old destination and retry.
    if (saved == EIO || saved == EEXIST || saved == EOPNOTSUPP) {
        if (!cu_remove_entry(destination, false, true, 0)) {
            unlink(temporary);
            return false;
        }
        if (rename(temporary, destination) == 0)
            return true;
        saved = errno;
    }
    unlink(temporary);
    errno = saved;
    cu_fail(destination);
    return false;
}

COREUTIL_COMMAND(ln)
{
    bool symbolic = false;
    bool force = false;
    int option;
    while ((option = cu_getopt(argc, argv, "sf", synopsis)) != -1) {
        if (option == 's')
            symbolic = true;
        else
            force = true;
    }
    const int sources = argc - optind - 1;
    if (sources < 1)
        cu_usage(synopsis);

    const char *target = argv[argc - 1];
    struct stat target_info;
    const bool target_directory = stat(target, &target_info) == 0 && S_ISDIR(target_info.st_mode);
    if (sources > 1 && !target_directory) {
        cu_error("%s: is not a directory", target);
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
        if (!make_link(source, destination, symbolic, force))
            status = 1;
    }
    return status;
}
