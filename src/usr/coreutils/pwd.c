#include <limits.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-L|-P]";

COREUTIL_COMMAND(pwd)
{
    int option;
    while ((option = cu_getopt(argc, argv, "LP", synopsis)) != -1) {
        // Without symlinks the logical and the physical path are the same.
        (void)option;
    }
    if (optind != argc)
        cu_usage(synopsis);
    char path[PATH_MAX];
    if (!getcwd(path, sizeof(path))) {
        cu_fail("getcwd");
        return 1;
    }
    const size_t length = strlen(path);
    path[length] = '\n';
    if (cu_write_all(STDOUT_FILENO, path, length + 1) != CU_COPY_OK) {
        cu_fail("stdout");
        return 1;
    }
    return 0;
}
