#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-sf] source ... target";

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
        if (force && !cu_remove_entry(destination, false, true, 0)) {
            status = 1;
            continue;
        }
        const int result = symbolic ? symlink(source, destination) : link(source, destination);
        if (result != 0) {
            cu_fail(destination);
            status = 1;
        }
    }
    return status;
}
