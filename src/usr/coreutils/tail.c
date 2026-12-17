#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-f] [-c bytes | -n lines] [file ...]";

// How often a followed file is checked for more data, in milliseconds.
#define CU_TAIL_POLL_MS 250

typedef struct
{
    bool lines;      // count lines; otherwise bytes
    bool from_start; // +N: print from the N-th unit instead of the last N
    bool follow;
    uint64_t count;
} TailOptions;

// An input that stays open after -f printed what was there.
typedef struct
{
    int fd; // negative once the input is gone
    const char *operand;
    bool regular;
    off_t offset; // regular files: how much has been printed
} Followed;

static bool put(int fd, const uint8_t *data, size_t size)
{
    if (size == 0)
        return true;
    if (cu_write_all(fd, data, size) != CU_COPY_OK) {
        cu_fail("stdout");
        return false;
    }
    return true;
}

static bool print_header(const char *path, bool leading_newline)
{
    CuBuf header = {0};
    if (leading_newline)
        cu_buf_putc(&header, '\n');
    cu_buf_puts(&header, "==> ");
    cu_buf_puts(&header, path);
    cu_buf_puts(&header, " <==\n");
    const bool ok = put(STDOUT_FILENO, header.data, header.size);
    free(header.data);
    return ok;
}

// Where the output starts inside a complete input of `size` bytes.
static size_t tail_start(const TailOptions *options, const uint8_t *data, size_t size)
{
    if (!options->lines) {
        if (options->from_start) {
            const uint64_t skip = options->count > 0 ? options->count - 1 : 0;
            return skip > size ? size : (size_t)skip;
        }
        return size > options->count ? size - (size_t)options->count : 0;
    }
    if (options->count == 0)
        return size;

    if (options->from_start) {
        // Skip count - 1 complete lines.
        size_t position = 0;
        for (uint64_t skipped = 1; skipped < options->count && position < size; skipped++) {
            const uint8_t *newline = memchr(data + position, '\n', size - position);
            if (!newline)
                return size;
            position = (size_t)(newline - data) + 1;
        }
        return position;
    }

    // The last `count` lines. A final newline ends its line instead of
    // starting another, so the output starts right after the count-th
    // newline seen from the end.
    size_t end = size;
    if (end > 0 && data[end - 1] == '\n')
        end--;
    uint64_t newlines = 0;
    for (size_t position = end; position > 0; position--) {
        if (data[position - 1] != '\n')
            continue;
        if (++newlines == options->count)
            return position;
    }
    return 0;
}

// Reads one chunk, retrying EINTR. Returns 0 at end of file and -1 after
// reporting a read error against `operand`.
static ssize_t read_chunk(int fd, uint8_t *buffer, const char *operand)
{
    for (;;) {
        const ssize_t got = read(fd, buffer, CU_IO_BYTES);
        if (got >= 0)
            return got;
        if (errno != EINTR) {
            cu_fail(operand);
            return -1;
        }
    }
}

static bool tail_stream_bytes_last(int fd, uint64_t count, const char *operand)
{
    const size_t capacity = (size_t)count;
    uint8_t *ring = capacity ? malloc(capacity) : NULL;
    if (capacity && !ring) {
        cu_fail(operand);
        return false;
    }
    uint8_t *chunk = cu_alloc(CU_IO_BYTES);
    size_t filled = 0;
    size_t position = 0; // next slot to write
    bool ok = true;
    for (;;) {
        const ssize_t got = read_chunk(fd, chunk, operand);
        if (got < 0) {
            ok = false;
            break;
        }
        if (got == 0)
            break;
        const uint8_t *next = chunk;
        size_t left = (size_t)got;
        while (left > 0 && capacity > 0) {
            const size_t room = capacity - position < left ? capacity - position : left;
            memcpy(ring + position, next, room);
            position = (position + room) % capacity;
            if (filled < capacity)
                filled += room;
            next += room;
            left -= room;
        }
    }
    if (ok && filled > 0) {
        const size_t start = (position + capacity - filled) % capacity;
        const size_t first = capacity - start < filled ? capacity - start : filled;
        ok = put(STDOUT_FILENO, ring + start, first) && put(STDOUT_FILENO, ring, filled - first);
    }
    free(ring);
    free(chunk);
    return ok;
}

static bool tail_stream_bytes_from(int fd, uint64_t count, const char *operand)
{
    const uint64_t skip = count > 0 ? count - 1 : 0;
    uint64_t skipped = 0;
    uint8_t *chunk = cu_alloc(CU_IO_BYTES);
    bool ok = true;
    for (;;) {
        const ssize_t got = read_chunk(fd, chunk, operand);
        if (got < 0) {
            ok = false;
            break;
        }
        if (got == 0)
            break;
        size_t dropped = 0;
        if (skipped < skip) {
            const uint64_t wanted = skip - skipped;
            dropped = wanted < (uint64_t)got ? (size_t)wanted : (size_t)got;
            skipped += dropped;
        }
        if (dropped < (size_t)got) {
            ok = put(STDOUT_FILENO, chunk + dropped, (size_t)got - dropped) &&
                 cu_stream(STDOUT_FILENO, fd) == CU_COPY_OK;
            break;
        }
    }
    free(chunk);
    return ok;
}

static bool tail_stream_lines_from(int fd, uint64_t count, const char *operand)
{
    const uint64_t need = count > 0 ? count - 1 : 0;
    uint64_t skipped = 0; // complete lines crossed
    uint8_t *chunk = cu_alloc(CU_IO_BYTES);
    bool ok = true;
    for (;;) {
        const ssize_t got = read_chunk(fd, chunk, operand);
        if (got < 0) {
            ok = false;
            break;
        }
        if (got == 0)
            break;
        const uint8_t *next = chunk;
        size_t left = (size_t)got;
        while (skipped < need && left > 0) {
            const uint8_t *newline = memchr(next, '\n', left);
            if (!newline) {
                left = 0;
                break;
            }
            skipped++;
            left -= (size_t)(newline - next) + 1;
            next = newline + 1;
        }
        if (skipped >= need) {
            ok = put(STDOUT_FILENO, next, left) && cu_stream(STDOUT_FILENO, fd) == CU_COPY_OK;
            break;
        }
    }
    free(chunk);
    return ok;
}

static uint64_t count_newlines(const uint8_t *data, size_t size)
{
    uint64_t newlines = 0;
    while (size > 0) {
        const uint8_t *newline = memchr(data, '\n', size);
        if (!newline)
            break;
        newlines++;
        size -= (size_t)(newline - data) + 1;
        data = newline + 1;
    }
    return newlines;
}

// The last lines of a stream. What has been read is buffered, and whenever
// the buffer holds more than the wanted lines it is trimmed to start exactly
// where tail_start says, so memory follows the size of those lines, not of
// the whole input.
static bool tail_stream_lines_last(int fd, const TailOptions *options, const char *operand)
{
    CuBuf pending = {NULL, 0, 0};
    uint64_t buffered = 0; // newlines currently buffered
    uint8_t *chunk = cu_alloc(CU_IO_BYTES);
    bool ok = true;
    for (;;) {
        const ssize_t got = read_chunk(fd, chunk, operand);
        if (got < 0) {
            ok = false;
            break;
        }
        if (got == 0)
            break;
        cu_buf_put(&pending, chunk, (size_t)got);
        buffered += count_newlines(chunk, (size_t)got);
        if (pending.size >= 2 * CU_IO_BYTES && buffered > options->count) {
            const size_t start = tail_start(options, pending.data, pending.size);
            if (start > 0) {
                memmove(pending.data, pending.data + start, pending.size - start);
                pending.size -= start;
                buffered = count_newlines(pending.data, pending.size);
            }
        }
    }
    if (ok) {
        const size_t start = tail_start(options, pending.data, pending.size);
        ok = put(STDOUT_FILENO, pending.data + start, pending.size - start);
    }
    free(pending.data);
    free(chunk);
    return ok;
}

static bool tail_stream(int fd, const TailOptions *options, const char *operand)
{
    if (!options->lines)
        return options->from_start ? tail_stream_bytes_from(fd, options->count, operand)
                                   : tail_stream_bytes_last(fd, options->count, operand);
    return options->from_start ? tail_stream_lines_from(fd, options->count, operand)
                               : tail_stream_lines_last(fd, options, operand);
}

// Prints what a followed regular file has gained since the last pass.
static bool follow_regular(Followed *file, uint8_t *buffer)
{
    struct stat info;
    if (fstat(file->fd, &info) != 0) {
        cu_fail(file->operand);
        return false;
    }
    // A file that shrank was replaced or truncated: continue from its new end.
    if (info.st_size < file->offset)
        file->offset = info.st_size;
    bool ok = true;
    while (ok && info.st_size > file->offset) {
        const size_t want =
            (size_t)(info.st_size - file->offset) < CU_IO_BYTES ? (size_t)(info.st_size - file->offset) : CU_IO_BYTES;
        const ssize_t got = pread(file->fd, buffer, want, file->offset);
        if (got <= 0)
            break;
        ok = put(STDOUT_FILENO, buffer, (size_t)got);
        file->offset += got;
    }
    return ok;
}

// Prints what a followed pipe or terminal has received; a closed writer ends
// the follow for that input.
static bool follow_stream(Followed *file, uint8_t *buffer)
{
    struct pollfd ready = {file->fd, POLLIN, 0};
    if (poll(&ready, 1, 0) <= 0)
        return true;
    const ssize_t got = read(file->fd, buffer, CU_IO_BYTES);
    if (got < 0) {
        if (errno == EINTR)
            return true;
        cu_fail(file->operand);
        return false;
    }
    if (got == 0) {
        close(file->fd);
        file->fd = -1;
        return true;
    }
    return put(STDOUT_FILENO, buffer, (size_t)got);
}

COREUTIL_COMMAND(tail)
{
    TailOptions options = {true, false, false, 10};

    // The old spellings "-20", "+20" and "-20f", "-20c", "-20b", "-20l".
    if (argc > 1 && (argv[1][0] == '-' || argv[1][0] == '+') && argv[1][1] >= '0' && argv[1][1] <= '9') {
        const char *text = argv[1] + 1;
        char digits[24];
        size_t length = 0;
        while (*text >= '0' && *text <= '9' && length < sizeof(digits) - 1)
            digits[length++] = *text++;
        digits[length] = '\0';
        if (!cu_parse_u64(digits, &options.count))
            cu_bad_number("line count", digits);
        options.from_start = argv[1][0] == '+';
        for (; *text; text++) {
            if (*text == 'f') {
                options.follow = true;
            } else if (*text == 'b') {
                options.lines = false;
                options.count *= 512;
            } else if (*text == 'c') {
                options.lines = false;
            } else if (*text == 'l') {
                options.lines = true;
            } else {
                cu_error("invalid option -- %c", *text);
                cu_usage(synopsis);
            }
        }
        optind = 2;
    }

    int option;
    while ((option = cu_getopt(argc, argv, "c:fn:", synopsis)) != -1) {
        if (option == 'f') {
            options.follow = true;
            continue;
        }
        options.lines = option == 'n';
        const char *text = optarg;
        options.from_start = *text == '+';
        if (options.from_start)
            text++;
        if (!cu_parse_u64(text, &options.count))
            cu_bad_number(options.lines ? "line count" : "byte count", optarg);
    }

    const int count = argc - optind;
    const int inputs = count > 0 ? count : 1;
    Followed *followed = options.follow ? cu_alloc(sizeof(Followed) * (size_t)inputs) : NULL;
    int followed_count = 0;
    int status = 0;
    // While following, output that moves to another file is announced.
    const char *last_printed = NULL;

    for (int i = 0; i < inputs; i++) {
        const char *path = count > 0 ? argv[optind + i] : "-";
        const bool standard_input = strcmp(path, "-") == 0;
        const char *operand = standard_input ? "stdin" : path;
        if (count > 1) {
            (void)print_header(path, false);
            last_printed = path;
        }

        int fd = STDIN_FILENO;
        bool opened = true;
        if (!standard_input) {
            fd = open(path, O_RDONLY);
            opened = fd >= 0;
        }
        if (!opened) {
            cu_fail(path);
            status = 1;
        } else {
            struct stat info;
            const bool regular = fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
            off_t offset = 0;
            bool ok = true;
            if (regular && info.st_size > 0) {
                CuView view;
                if (cu_view_file(fd, (size_t)info.st_size, &view)) {
                    const size_t start = tail_start(&options, view.data, view.size);
                    ok = put(STDOUT_FILENO, view.data + start, view.size - start);
                    offset = (off_t)view.size;
                    cu_view_release(&view);
                } else {
                    cu_fail(operand);
                    ok = false;
                }
            } else if (!regular) {
                ok = tail_stream(fd, &options, operand);
            }
            if (!ok)
                status = 1;
            if (options.follow)
                followed[followed_count++] = (Followed){fd, operand, regular, offset};
            else if (!standard_input)
                close(fd);
        }

        if (count > 1 && i + 1 < inputs)
            if (cu_write_all(STDOUT_FILENO, "\n", 1) != CU_COPY_OK)
                cu_fail("stdout");
    }

    if (options.follow) {
        uint8_t *buffer = cu_alloc(CU_IO_BYTES);
        for (;;) {
            struct timespec delay = {0, CU_TAIL_POLL_MS * 1000000L};
            nanosleep(&delay, NULL);

            int live = 0;
            for (int i = 0; i < followed_count; i++) {
                Followed *file = &followed[i];
                if (file->fd < 0)
                    continue;
                live++;
                if (count > 1 && file->operand != last_printed) {
                    (void)print_header(file->operand, true);
                    last_printed = file->operand;
                }
                const bool ok = file->regular ? follow_regular(file, buffer) : follow_stream(file, buffer);
                if (!ok) {
                    close(file->fd);
                    file->fd = -1;
                    status = 1;
                }
            }
            if (live == 0)
                break;
        }
        free(buffer);
    }
    free(followed);
    return status;
}
