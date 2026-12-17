#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "coreutils.h"

static const char synopsis[] = "[-Rrpf] source ... target";

COREUTIL_COMMAND(cp)
{
    bool recursive = false;
    bool preserve = false;
    bool force = false;
    int option;
    while ((option = cu_getopt(argc, argv, "Rrpf", synopsis)) != -1) {
        if (option == 'R' || option == 'r')
            recursive = true;
        else if (option == 'p')
            preserve = true;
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
        errno = ENOTDIR;
        cu_fail(target);
        return 1;
    }

    int status = 0;
    for (int i = 0; i < sources; i++) {
        const char *source = argv[optind + i];
        struct stat source_info;
        if (stat(source, &source_info) != 0) {
            cu_fail(source);
            status = 1;
            continue;
        }
        if (S_ISDIR(source_info.st_mode) && !recursive) {
            errno = EISDIR;
            cu_fail(source);
            status = 1;
            continue;
        }

        char destination[CU_PATH_MAX];
        if (!cu_target_path(destination, sizeof(destination), source, target, target_directory)) {
            cu_fail(target_directory ? source : target);
            status = 1;
            continue;
        }
        if (!cu_copy_entry(source, destination, preserve, force, 0))
            status = 1;
    }
    return status;
}
