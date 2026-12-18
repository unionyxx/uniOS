#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "string [suffix]";

COREUTIL_COMMAND(basename)
{
    while (cu_getopt(argc, argv, "", synopsis) != -1) {
    }
    const int operands = argc - optind;
    if (operands < 1 || operands > 2)
        cu_usage(synopsis);
    const char *string = argv[optind];

    size_t length = strlen(string);
    if (length == 0) { // an empty name stays empty
        return cu_write_all(STDOUT_FILENO, "\n", 1) == CU_COPY_OK ? 0 : 1;
    }
    // Trailing slashes name the same directory entry.
    while (length > 0 && string[length - 1] == '/')
        length--;
    if (length == 0) { // nothing but slashes: the root
        return cu_write_all(STDOUT_FILENO, "/\n", 2) == CU_COPY_OK ? 0 : 1;
    }
    // Everything up to the last slash is the directory.
    size_t start = 0;
    for (size_t position = length; position > 0; position--) {
        if (string[position - 1] == '/') {
            start = position;
            break;
        }
    }
    length -= start;
    const char *name = string + start;

    // A suffix is removed when it is a real ending, not the whole name.
    if (operands == 2) {
        const char *suffix = argv[optind + 1];
        const size_t suffix_length = strlen(suffix);
        if (suffix_length > 0 && length > suffix_length &&
            memcmp(name + length - suffix_length, suffix, suffix_length) == 0) {
            length -= suffix_length;
        }
    }

    CuBuf out = {NULL, 0, 0};
    cu_buf_put(&out, name, length);
    cu_buf_putc(&out, '\n');
    const bool ok = cu_write_all(STDOUT_FILENO, out.data, out.size) == CU_COPY_OK;
    free(out.data);
    if (!ok)
        cu_fail("stdout");
    return ok ? 0 : 1;
}
