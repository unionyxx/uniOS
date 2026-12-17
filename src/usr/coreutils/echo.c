#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-n] [string ...]";

COREUTIL_COMMAND(echo)
{
    bool newline = true;
    while (cu_getopt(argc, argv, "n", synopsis) != -1)
        newline = false;

    CuBuf line = {NULL, 0, 0};
    for (int i = optind; i < argc; i++) {
        if (i > optind)
            cu_buf_putc(&line, ' ');
        cu_buf_puts(&line, argv[i]);
    }
    if (newline)
        cu_buf_putc(&line, '\n');
    const bool ok = cu_write_all(STDOUT_FILENO, line.data, line.size) == CU_COPY_OK;
    const int saved = errno;
    free(line.data);
    errno = saved;
    if (!ok)
        cu_fail("stdout");
    return ok ? 0 : 1;
}
