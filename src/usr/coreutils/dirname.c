#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "string ...";

// Appends the directory part of `string`: everything before the last slash
// with trailing slashes removed. A name without a slash lives in ".", and the
// root is its own directory.
static void put_dirname(CuBuf *out, const char *string)
{
    size_t length = strlen(string);
    // Trailing slashes do not start a new component. A leading slash is kept
    // so that "/" stays one character long.
    while (length > 1 && string[length - 1] == '/')
        length--;

    size_t last = length; // position of the last slash, if any
    for (size_t position = length; position > 0; position--) {
        if (string[position - 1] == '/') {
            last = position - 1;
            break;
        }
    }
    if (last == length) {
        cu_buf_putc(out, '.');
    } else if (last == 0) {
        cu_buf_putc(out, '/');
    } else {
        while (last > 1 && string[last - 1] == '/')
            last--;
        cu_buf_put(out, string, last);
    }
}

COREUTIL_COMMAND(dirname)
{
    while (cu_getopt(argc, argv, "", synopsis) != -1) {
    }
    if (optind == argc)
        cu_usage(synopsis);
    CuBuf out = {NULL, 0, 0};
    for (int i = optind; i < argc; i++) {
        put_dirname(&out, argv[i]);
        cu_buf_putc(&out, '\n');
    }
    const bool ok = cu_write_all(STDOUT_FILENO, out.data, out.size) == CU_COPY_OK;
    free(out.data);
    if (!ok)
        cu_fail("stdout");
    return ok ? 0 : 1;
}
