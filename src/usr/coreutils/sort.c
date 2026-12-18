#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-nruf] [-o output] [file ...]";

typedef struct
{
    char *data;
    size_t size;
    double number;
} SortLine;

typedef struct
{
    SortLine *items;
    size_t count;
    size_t capacity;
} SortLines;

typedef struct
{
    bool numeric;
    bool reverse;
    bool unique;
    bool fold;
} SortOptions;

typedef struct
{
    int fd;
    uint8_t *chunk;
    size_t offset;
    size_t used;
} LineReader;

static bool read_line(LineReader *reader, CuBuf *line)
{
    line->size = 0;
    for (;;) {
        if (reader->offset == reader->used) {
            const ssize_t got = read(reader->fd, reader->chunk, CU_IO_BYTES);
            if (got < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            if (got == 0)
                return true;
            reader->offset = 0;
            reader->used = (size_t)got;
        }
        const size_t left = reader->used - reader->offset;
        const void *found = memchr(reader->chunk + reader->offset, '\n', left);
        const size_t size = found ? (size_t)((const uint8_t *)found - (reader->chunk + reader->offset)) + 1 : left;
        cu_buf_put(line, reader->chunk + reader->offset, size);
        reader->offset += size;
        if (found)
            return true;
    }
}

static bool append_line(SortLines *lines, CuBuf *line, bool numeric)
{
    if (line->size == 0)
        return true;
    if (lines->count == lines->capacity) {
        const size_t capacity = lines->capacity ? lines->capacity * 2 : 64;
        if (capacity < lines->capacity || capacity > SIZE_MAX / sizeof(*lines->items)) {
            errno = ENOMEM;
            return false;
        }
        SortLine *grown = realloc(lines->items, capacity * sizeof(*lines->items));
        if (!grown)
            return false;
        lines->items = grown;
        lines->capacity = capacity;
    }
    // Every output record is terminated, including an unterminated final input
    // record. Otherwise it could merge with the next line after sorting.
    if (line->data[line->size - 1] != '\n')
        cu_buf_putc(line, '\n');
    cu_buf_putc(line, '\0');
    SortLine *item = &lines->items[lines->count++];
    item->data = (char *)line->data;
    item->size = line->size - 1;
    item->number = 0;
    if (numeric) {
        char *end;
        errno = 0;
        const double value = strtod(item->data, &end);
        if (end != item->data)
            item->number = value;
    }
    line->data = NULL;
    line->size = line->capacity = 0;
    return true;
}

static bool read_lines(int fd, SortLines *lines, bool numeric)
{
    LineReader reader = {.fd = fd, .chunk = cu_alloc(CU_IO_BYTES)};
    CuBuf line = {NULL, 0, 0};
    bool ok = true;
    for (;;) {
        if (!read_line(&reader, &line)) {
            ok = false;
            break;
        }
        if (line.size == 0)
            break;
        if (!append_line(lines, &line, numeric)) {
            ok = false;
            break;
        }
    }
    free(line.data);
    free(reader.chunk);
    return ok;
}

static int text_compare(const SortLine *a, const SortLine *b, bool fold)
{
    const size_t common = a->size < b->size ? a->size : b->size;
    for (size_t i = 0; i < common; i++) {
        unsigned int ac = (uint8_t)a->data[i];
        unsigned int bc = (uint8_t)b->data[i];
        if (fold) {
            if (ac >= 'A' && ac <= 'Z')
                ac += 'a' - 'A';
            if (bc >= 'A' && bc <= 'Z')
                bc += 'a' - 'A';
        }
        if (ac != bc)
            return ac < bc ? -1 : 1;
    }
    if (a->size == b->size)
        return 0;
    return a->size < b->size ? -1 : 1;
}

static int compare(const SortLine *a, const SortLine *b, const SortOptions *options)
{
    int result;
    if (options->numeric) {
        const bool a_nan = a->number != a->number;
        const bool b_nan = b->number != b->number;
        if (a_nan || b_nan)
            result = a_nan ? (b_nan ? 0 : -1) : 1;
        else
            result = a->number < b->number ? -1 : (a->number > b->number ? 1 : 0);
    } else {
        result = text_compare(a, b, options->fold);
    }
    return options->reverse ? -result : result;
}

static void merge_sort(SortLine *items, size_t count, const SortOptions *options)
{
    if (count < 2)
        return;
    SortLine *work = cu_alloc(count * sizeof(*work));
    SortLine *source = items;
    SortLine *destination = work;
    for (size_t width = 1; width < count;) {
        for (size_t start = 0; start < count; start += width * 2) {
            const size_t middle = start + width < count ? start + width : count;
            const size_t end = middle + width < count ? middle + width : count;
            size_t left = start;
            size_t right = middle;
            size_t out = start;
            while (left < middle && right < end) {
                if (compare(&source[left], &source[right], options) <= 0)
                    destination[out++] = source[left++];
                else
                    destination[out++] = source[right++];
            }
            while (left < middle)
                destination[out++] = source[left++];
            while (right < end)
                destination[out++] = source[right++];
        }
        SortLine *swap = source;
        source = destination;
        destination = swap;
        if (width > count / 2)
            break;
        width *= 2;
    }
    if (source != items)
        memcpy(items, source, count * sizeof(*items));
    free(work);
}

COREUTIL_COMMAND(sort)
{
    SortOptions options = {0};
    const char *output_path = NULL;
    int option;
    while ((option = cu_getopt(argc, argv, "nrufo:", synopsis)) != -1) {
        if (option == 'n')
            options.numeric = true;
        else if (option == 'r')
            options.reverse = true;
        else if (option == 'u')
            options.unique = true;
        else if (option == 'f')
            options.fold = true;
        else
            output_path = optarg;
    }

    SortLines lines = {0};
    int status = 0;
    if (optind == argc) {
        if (!read_lines(STDIN_FILENO, &lines, options.numeric)) {
            cu_fail("stdin");
            status = 1;
        }
    }
    for (int i = optind; i < argc; i++) {
        const bool standard_input = strcmp(argv[i], "-") == 0;
        const int fd = standard_input ? STDIN_FILENO : open(argv[i], O_RDONLY);
        if (fd < 0) {
            cu_fail(argv[i]);
            status = 1;
            continue;
        }
        if (!read_lines(fd, &lines, options.numeric)) {
            cu_fail(standard_input ? "stdin" : argv[i]);
            status = 1;
        }
        if (!standard_input)
            close(fd);
    }
    merge_sort(lines.items, lines.count, &options);

    int output = STDOUT_FILENO;
    if (output_path) {
        // Open only after every input has been read, so -o may name an input.
        output = open(output_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (output < 0) {
            cu_fail(output_path);
            status = 1;
        }
    }
    if (output >= 0) {
        CuBuf out = {NULL, 0, 0};
        for (size_t i = 0; i < lines.count; i++) {
            if (options.unique && i != 0 && compare(&lines.items[i - 1], &lines.items[i], &options) == 0)
                continue;
            cu_buf_put(&out, lines.items[i].data, lines.items[i].size);
        }
        if (cu_write_all(output, out.data, out.size) != CU_COPY_OK) {
            cu_fail(output_path ? output_path : "stdout");
            status = 1;
        }
        free(out.data);
    }
    if (output_path && output >= 0 && close(output) != 0) {
        cu_fail(output_path);
        status = 1;
    }
    for (size_t i = 0; i < lines.count; i++)
        free(lines.items[i].data);
    free(lines.items);
    return status;
}
