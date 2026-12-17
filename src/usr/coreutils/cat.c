#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-u] [file ...]";

// Reports a failed copy against the operand it belongs to.
static bool copy(int fd, const char *operand)
{
    const CuCopyResult result = cu_copy(STDOUT_FILENO, fd);
    if (result == CU_COPY_OK)
        return true;
    cu_fail(result == CU_COPY_WRITE_FAILED ? "stdout" : operand);
    return false;
}

COREUTIL_COMMAND(cat)
{
    // -u asks for unbuffered output, which is the only way cat writes.
    while (cu_getopt(argc, argv, "u", synopsis) != -1) {
    }

    int status = 0;
    if (optind == argc && !copy(STDIN_FILENO, "stdin"))
        status = 1;
    for (int i = optind; i < argc; i++) {
        const bool standard_input = strcmp(argv[i], "-") == 0;
        int fd = STDIN_FILENO;
        if (!standard_input) {
            fd = open(argv[i], O_RDONLY);
            if (fd < 0) {
                cu_fail(argv[i]);
                status = 1;
                continue;
            }
        }
        if (!copy(fd, standard_input ? "stdin" : argv[i]))
            status = 1;
        if (!standard_input)
            close(fd);
    }
    return status;
}
