#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "-b list | -c list | -f list [-d delim] [-s] [file ...]";

// A list is comma-separated items N, N-M, N- and -M, all one-based.
typedef struct
{
    size_t lo;
    size_t hi;
} Range;

static bool parse_number(const char *first, const char *last, size_t *out)
{
    size_t value = 0;
    for (const char *p = first; p < last; p++) {
        const size_t digit = (size_t)(*p - '0');
        if (value > (SIZE_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

static bool parse_list(const char *text, Range *ranges, size_t capacity, size_t *out_count)
{
    size_t count = 0;
    while (*text) {
        if (count == capacity || *text == ',')
            return false;
        size_t lo = 0, hi = 0;
        const char *end = text;
        while (*end >= '0' && *end <= '9')
            end++;
        // No leading number means the range starts at the first unit.
        const bool has_first = end != text;
        if (!has_first)
            lo = 1;
        else if (!parse_number(text, end, &lo))
            return false;
        if (*end == '-') {
            end++;
            const char *last = end;
            while (*last >= '0' && *last <= '9')
                last++;
            if (last == end) {
                if (!has_first)
                    return false; // a bare '-' is not a range
                hi = SIZE_MAX;
            } else if (!parse_number(end, last, &hi)) {
                return false;
            }
            end = last;
        } else {
            hi = lo;
        }
        if (lo == 0 || hi < lo)
            return false;
        ranges[count].lo = lo;
        ranges[count].hi = hi;
        count++;
        if (*end == '\0')
            break;
        if (*end != ',' || end[1] == '\0')
            return false;
        text = end + 1;
    }
    *out_count = count;
    return count > 0;
}

static bool in_ranges(const Range *ranges, size_t count, size_t position)
{
    for (size_t i = 0; i < count; i++) {
        if (position >= ranges[i].lo && position <= ranges[i].hi)
            return true;
    }
    return false;
}

// Byte positions are selected in ascending order, without duplicate output
// when ranges overlap. Even an empty selection is still an output line.
static bool emit_bytes(CuBuf *out, const char *line, size_t length, const Range *ranges, size_t count)
{
    for (size_t position = 1; position <= length; position++) {
        if (in_ranges(ranges, count, position))
            cu_buf_putc(out, line[position - 1]);
    }
    return true;
}

static bool emit_fields(CuBuf *out, const char *line, size_t length, char delimiter, bool suppress, const Range *ranges,
                        size_t count)
{
    if (!memchr(line, delimiter, length)) {
        if (suppress)
            return false;
        cu_buf_put(out, line, length);
        return true;
    }
    size_t field = 1;
    size_t start = 0;
    bool first = true;
    for (size_t i = 0; i <= length; i++) {
        if (i != length && line[i] != delimiter)
            continue;
        if (in_ranges(ranges, count, field)) {
            if (!first)
                cu_buf_putc(out, delimiter);
            cu_buf_put(out, line + start, i - start);
            first = false;
        }
        field++;
        start = i + 1;
    }
    return true;
}

typedef struct
{
    Range ranges[64];
    size_t count;
    bool fields; // -f: fields, otherwise bytes
    char delimiter;
    bool suppress; // -s: drop lines without a delimiter
} Options;

static bool process_line(CuBuf *out, const Options *options, const char *line, size_t length)
{
    return options->fields
               ? emit_fields(out, line, length, options->delimiter, options->suppress, options->ranges, options->count)
               : emit_bytes(out, line, length, options->ranges, options->count);
}

// Reads a whole file and cuts each line, preserving whether it ended with a
// newline.
static bool cut_file(int fd, const Options *options)
{
    uint8_t *chunk = cu_alloc(CU_IO_BYTES);
    CuBuf line = {NULL, 0, 0};
    CuBuf out = {NULL, 0, 0};
    bool ok = true;
    for (;;) {
        const ssize_t got = read(fd, chunk, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (got == 0)
            break;
        size_t start = 0;
        for (ssize_t i = 0; i < got; i++) {
            if (chunk[i] != '\n')
                continue;
            cu_buf_put(&line, chunk + start, (size_t)(i - start));
            if (process_line(&out, options, (const char *)line.data, line.size))
                cu_buf_putc(&out, '\n');
            line.size = 0;
            start = (size_t)i + 1;
        }
        cu_buf_put(&line, chunk + start, (size_t)got - start);
        if (cu_write_all(STDOUT_FILENO, out.data, out.size) != CU_COPY_OK) {
            ok = false;
            break;
        }
        out.size = 0;
    }
    if (ok && line.size > 0) {
        process_line(&out, options, (const char *)line.data, line.size);
        if (cu_write_all(STDOUT_FILENO, out.data, out.size) != CU_COPY_OK)
            ok = false;
    }
    if (!ok)
        cu_fail("input");
    free(chunk);
    free(line.data);
    free(out.data);
    return ok;
}

COREUTIL_COMMAND(cut)
{
    Options options = {.delimiter = '\t'};
    const char *list = NULL;
    char mode = '\0';
    bool delimiter_given = false;
    bool no_split = false;
    int option;
    while ((option = cu_getopt(argc, argv, "b:c:f:d:ns", synopsis)) != -1) {
        if (option == 'b' || option == 'c' || option == 'f') {
            if (mode != '\0' && mode != option)
                cu_usage(synopsis);
            mode = (char)option;
            options.fields = option == 'f';
            list = optarg;
        } else if (option == 'd') {
            if (optarg[0] == '\0' || optarg[1] != '\0') {
                cu_error("the delimiter must be a single character: %s", optarg);
                return 2;
            }
            options.delimiter = optarg[0];
            delimiter_given = true;
        } else if (option == 's') {
            options.suppress = true;
        } else {
            // -n only matters for multi-byte characters, which cut does not
            // split here either.
            no_split = true;
        }
    }
    if (!list || (!options.fields && (delimiter_given || options.suppress)) || (no_split && mode != 'b'))
        cu_usage(synopsis);
    if (!parse_list(list, options.ranges, sizeof(options.ranges) / sizeof(options.ranges[0]), &options.count)) {
        cu_error("invalid list: %s", list);
        return 2;
    }

    int status = 0;
    if (optind == argc && !cut_file(STDIN_FILENO, &options))
        status = 1;
    for (int i = optind; i < argc; i++) {
        const bool standard_input = strcmp(argv[i], "-") == 0;
        const int fd = standard_input ? STDIN_FILENO : open(argv[i], O_RDONLY);
        if (fd < 0) {
            cu_fail(argv[i]);
            status = 1;
            continue;
        }
        if (!cut_file(fd, &options))
            status = 1;
        if (!standard_input)
            close(fd);
    }
    return status;
}
