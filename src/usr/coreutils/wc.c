#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-c | -m] [-lw] [file ...]";

typedef struct
{
    uint64_t lines;
    uint64_t words;
    uint64_t bytes;
    uint64_t chars; // code points: bytes minus UTF-8 continuation bytes
} Counts;

// Counts one chunk. `in_word` carries the word state across chunks. A word is
// a run of characters other than space, tab, newline, vertical tab, form feed
// and carriage return.
static void count_bytes(Counts *counts, const uint8_t *data, size_t size, bool *in_word)
{
    counts->bytes += size;
    const uint8_t *next = data;
    const uint8_t *end = data + size;
    while (next < end) {
        const uint8_t *newline = memchr(next, '\n', (size_t)(end - next));
        const uint8_t *stop = newline ? newline + 1 : end;
        for (; next < stop; next++) {
            const uint8_t c = *next;
            if (c >= 0x80u && c < 0xC0u)
                continue;
            counts->chars++;
            if (c == ' ' || (c >= '\t' && c <= '\r')) {
                *in_word = false;
            } else {
                if (!*in_word)
                    counts->words++;
                *in_word = true;
            }
        }
        if (!newline)
            break;
        counts->lines++;
    }
}

// A regular file is counted through its mapping; everything else streams.
static bool wc_file(const char *operand, int fd, Counts *counts)
{
    bool in_word = false;
    struct stat info;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0) {
        CuView view;
        if (cu_view_file(fd, (size_t)info.st_size, &view)) {
            count_bytes(counts, view.data, view.size, &in_word);
            cu_view_release(&view);
            return true;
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
        count_bytes(counts, buffer, (size_t)got, &in_word);
    }
    free(buffer);
    return ok;
}

static size_t digits_of(uint64_t value)
{
    size_t digits = 1;
    while (value >= 10) {
        value /= 10;
        digits++;
    }
    return digits;
}

static size_t wider(size_t width, uint64_t value)
{
    const size_t digits = digits_of(value);
    return digits > width ? digits : width;
}

// One line: every column right-aligned to the widest value in that column.
static void put_row(CuBuf *out, const Counts *row, size_t line_width, size_t word_width, size_t byte_width,
                    size_t char_width, bool lines, bool words, bool bytes, bool chars, const char *name)
{
    bool first = true;
    const uint64_t values[4] = {row->lines, row->words, row->bytes, row->chars};
    const size_t widths[4] = {line_width, word_width, byte_width, char_width};
    const bool shown[4] = {lines, words, bytes, chars};
    for (size_t column = 0; column < 4; column++) {
        if (!shown[column])
            continue;
        if (!first)
            cu_buf_putc(out, ' ');
        cu_buf_put_u64_width(out, values[column], widths[column]);
        first = false;
    }
    if (name) {
        cu_buf_putc(out, ' ');
        cu_buf_puts(out, name);
    }
    cu_buf_putc(out, '\n');
}

COREUTIL_COMMAND(wc)
{
    bool lines = false, words = false, bytes = false, chars = false;
    int option;
    while ((option = cu_getopt(argc, argv, "clmw", synopsis)) != -1) {
        if (option == 'c')
            bytes = true;
        else if (option == 'm')
            chars = true;
        else if (option == 'l')
            lines = true;
        else
            words = true;
    }
    if (!lines && !words && !bytes && !chars)
        lines = words = bytes = true;

    const int count = argc - optind;
    const size_t rows = count > 0 ? (size_t)count : 1;
    Counts *table = cu_alloc(sizeof(Counts) * rows);
    memset(table, 0, sizeof(Counts) * rows);
    int status = 0;
    if (count == 0) {
        if (!wc_file("", STDIN_FILENO, &table[0]))
            status = 1;
    } else {
        for (int i = 0; i < count; i++) {
            const bool standard_input = strcmp(argv[optind + i], "-") == 0;
            const int fd = standard_input ? STDIN_FILENO : open(argv[optind + i], O_RDONLY);
            if (fd < 0) {
                cu_fail(argv[optind + i]);
                status = 1;
                continue;
            }
            if (!wc_file(argv[optind + i], fd, &table[i]))
                status = 1;
            if (!standard_input)
                close(fd);
        }
    }

    Counts total = {0, 0, 0, 0};
    for (size_t row = 0; row < rows; row++) {
        total.lines += table[row].lines;
        total.words += table[row].words;
        total.bytes += table[row].bytes;
        total.chars += table[row].chars;
    }
    const bool print_total = count > 1;
    size_t line_width = 1, word_width = 1, byte_width = 1, char_width = 1;
    for (size_t row = 0; row < rows; row++) {
        line_width = wider(line_width, table[row].lines);
        word_width = wider(word_width, table[row].words);
        byte_width = wider(byte_width, table[row].bytes);
        char_width = wider(char_width, table[row].chars);
    }
    if (print_total) {
        line_width = wider(line_width, total.lines);
        word_width = wider(word_width, total.words);
        byte_width = wider(byte_width, total.bytes);
        char_width = wider(char_width, total.chars);
    }

    CuBuf out = {NULL, 0, 0};
    for (size_t row = 0; row < rows; row++)
        put_row(&out, &table[row], line_width, word_width, byte_width, char_width, lines, words, bytes, chars,
                count > 0 ? argv[optind + (int)row] : NULL);
    if (print_total)
        put_row(&out, &total, line_width, word_width, byte_width, char_width, lines, words, bytes, chars, "total");
    const bool written = cu_write_all(STDOUT_FILENO, out.data, out.size) == CU_COPY_OK;
    free(out.data);
    free(table);
    if (!written)
        cu_fail("stdout");
    return status || !written ? 1 : 0;
}
