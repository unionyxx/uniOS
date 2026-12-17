#include "coreutils.h"

static const char synopsis[] = "[-f] [-r|-R] file ...";

COREUTIL_COMMAND(rm)
{
    bool force = false;
    bool recursive = false;
    int option;
    while ((option = cu_getopt(argc, argv, "frR", synopsis)) != -1) {
        if (option == 'f')
            force = true;
        else
            recursive = true;
    }
    if (optind == argc) {
        if (force)
            return 0;
        cu_usage(synopsis);
    }

    int status = 0;
    for (int i = optind; i < argc; i++) {
        if (!cu_remove_entry(argv[i], recursive, force, 0))
            status = 1;
    }
    return status;
}
