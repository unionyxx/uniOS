#include <unistd.h>

#include "coreutils.h"

COREUTIL_COMMAND(clear)
{
    static const char sequence[] = "\x1b[2J\x1b[H";
    while (cu_getopt(argc, argv, "", "") != -1) {
    }
    if (optind != argc)
        cu_usage("");
    if (cu_write_all(STDOUT_FILENO, sequence, sizeof(sequence) - 1) != CU_COPY_OK) {
        cu_fail("stdout");
        return 1;
    }
    return 0;
}
