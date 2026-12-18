#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-n lines | -c bytes] [file ...]";

// How much of an input head keeps.
typedef struct
{
    bool lines;         // count lines; otherwise bytes
    uint64_t remaining; // units still to print
} Limit;

// Feeds `size` bytes through the limit and writes what it keeps. Returns
// false when the output failed; `exhausted` tells whether the limit ran out.
static bool emit(Limit *limit, const uint8_t *data, size_t size, bool *exhausted, size_t *consumed)
{
    *consumed = 0;
    *exhausted = limit->remaining == 0;
    if (*exhausted || size == 0)
        return true;

    if (!limit->lines) {
        const size_t keep = size < limit->remaining ? size : (size_t)limit->remaining;
        if (cu_write_all(STDOUT_FILENO, data, keep) != CU_COPY_OK)
            return false;
        limit->remaining -= keep;
        *consumed = keep;
    } else {
        const uint8_t *next = data;
        size_t left = size;
        while (left > 0 && limit->remaining > 0) {
            const uint8_t *newline = memchr(next, '\n', left);
            const size_t line = newline ? (size_t)(newline - next) + 1 : left;
            if (cu_write_all(STDOUT_FILENO, next, line) != CU_COPY_OK)
                return false;
            limit->remaining--;
            *consumed += line;
            next += line;
            left -= line;
        }
    }
    *exhausted = limit->remaining == 0;
    return true;
}

// A regular file is scanned through its mapping; everything else streams.
static bool head_one(int fd, const char *operand, Limit limit)
{
    struct stat info;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
        const off_t offset = lseek(fd, 0, SEEK_CUR);
        if (offset >= info.st_size && offset >= 0)
            return true;
        if (offset >= 0) {
            CuView view;
            if (cu_view_file(fd, (size_t)info.st_size, &view)) {
                bool exhausted;
                size_t consumed;
                bool ok = emit(&limit, view.data, view.size, &exhausted, &consumed);
                if (!ok) {
                    cu_fail("stdout");
                } else if (lseek(fd, offset + (off_t)consumed, SEEK_SET) < 0) {
                    cu_fail(operand);
                    ok = false;
                }
                cu_view_release(&view);
                return ok;
            }
        }
    }

    uint8_t *buffer = cu_alloc(CU_IO_BYTES);
    bool ok = true;
    for (;;) {
        const ssize_t got = read(fd, buffer, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            cu_fail(operand);
            ok = false;
            break;
        }
        if (got == 0)
            break;
        bool exhausted;
        size_t consumed;
        if (!emit(&limit, buffer, (size_t)got, &exhausted, &consumed)) {
            cu_fail("stdout");
            ok = false;
            break;
        }
        if (exhausted)
            break;
    }
    free(buffer);
    return ok;
}

COREUTIL_COMMAND(head)
{
    Limit limit = {true, 10};

    // The old "-20" spelling of "-n 20".
    if (argc > 1 && argv[1][0] == '-' && argv[1][1] >= '0' && argv[1][1] <= '9') {
        if (!cu_parse_u64(argv[1] + 1, &limit.remaining))
            cu_bad_number("line count", argv[1] + 1);
        optind = 2;
    }

    int option;
    while ((option = cu_getopt(argc, argv, "n:c:", synopsis)) != -1) {
        limit.lines = option == 'n';
        if (!cu_parse_u64(optarg, &limit.remaining))
            cu_bad_number(limit.lines ? "line count" : "byte count", optarg);
    }

    const int count = argc - optind;
    int status = 0;
    if (count == 0 && !head_one(STDIN_FILENO, "stdin", limit))
        status = 1;
    for (int i = 0; i < count; i++) {
        const char *path = argv[optind + i];
        const bool standard_input = strcmp(path, "-") == 0;
        if (count > 1) {
            CuBuf header = {0};
            cu_buf_puts(&header, "==> ");
            cu_buf_puts(&header, path);
            cu_buf_puts(&header, " <==\n");
            if (cu_write_all(STDOUT_FILENO, header.data, header.size) != CU_COPY_OK) {
                cu_fail("stdout");
                status = 1;
            }
            free(header.data);
        }

        int fd = STDIN_FILENO;
        bool opened = true;
        if (!standard_input) {
            fd = open(path, O_RDONLY);
            opened = fd >= 0;
        }
        if (opened) {
            if (!head_one(fd, standard_input ? "stdin" : path, limit))
                status = 1;
            if (!standard_input)
                close(fd);
        } else {
            cu_fail(path);
            status = 1;
        }

        if (count > 1 && i + 1 < count && cu_write_all(STDOUT_FILENO, "\n", 1) != CU_COPY_OK) {
            cu_fail("stdout");
            status = 1;
        }
    }
    return status;
}
