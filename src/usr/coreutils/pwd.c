#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-L|-P]";

COREUTIL_COMMAND(pwd)
{
    bool physical = false;
    int option;
    while ((option = cu_getopt(argc, argv, "LP", synopsis)) != -1) {
        physical = option == 'P';
    }
    if (optind != argc)
        cu_usage(synopsis);
    char path[PATH_MAX];
    if (!getcwd(path, sizeof(path))) {
        cu_fail("getcwd");
        return 1;
    }
    if (!physical) {
        const char *logical = getenv("PWD");
        struct stat logical_info;
        struct stat physical_info;
        if (logical && logical[0] == '/' && stat(logical, &logical_info) == 0 && S_ISDIR(logical_info.st_mode) &&
            stat(path, &physical_info) == 0 && logical_info.st_dev == physical_info.st_dev &&
            logical_info.st_ino == physical_info.st_ino) {
            const size_t logical_length = strlen(logical);
            if (logical_length < sizeof(path))
                memcpy(path, logical, logical_length + 1);
        }
    }
    const size_t length = strlen(path);
    path[length] = '\n';
    if (cu_write_all(STDOUT_FILENO, path, length + 1) != CU_COPY_OK) {
        cu_fail("stdout");
        return 1;
    }
    return 0;
}
