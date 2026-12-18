#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"
#include "getopt.h"

const char *cu_prog = "coreutils";

// ---- diagnostics ------------------------------------------------------------

void cu_error(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fprintf(stderr, "%s: ", cu_prog);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

void cu_fail(const char *operand)
{
    const int saved = errno;
    cu_error("%s: %s", operand, strerror(saved));
    errno = saved;
}

void cu_usage(const char *synopsis)
{
    fprintf(stderr, "usage: %s %s\n", cu_prog, synopsis);
    exit(2);
}

int cu_getopt(int argc, char *const argv[], const char *optstring, const char *synopsis)
{
    opterr = 0; // the diagnostics below replace getopt's own
    const int option = getopt(argc, argv, optstring);
    if (option != '?')
        return option;

    const char *declared = optopt ? strchr(optstring, optopt) : NULL;
    if (declared && declared[1] == ':' && optopt != ':')
        cu_error("option requires an argument -- %c", optopt);
    else
        cu_error("illegal option -- %c", optopt);
    cu_usage(synopsis);
}

// ---- memory -----------------------------------------------------------------

void *cu_alloc(size_t size)
{
    void *block = malloc(size ? size : 1);
    if (!block) {
        cu_error("out of memory");
        exit(1);
    }
    return block;
}

void cu_buf_put(CuBuf *buf, const void *data, size_t size)
{
    if (size == 0)
        return;
    if (size > SIZE_MAX - buf->size) {
        cu_error("output too large");
        exit(1);
    }
    if (buf->size + size > buf->capacity) {
        size_t capacity = buf->capacity ? buf->capacity : 256;
        while (capacity < buf->size + size)
            capacity = capacity > SIZE_MAX / 2 ? SIZE_MAX : capacity * 2;
        uint8_t *grown = realloc(buf->data, capacity);
        if (!grown) {
            cu_error("out of memory");
            exit(1);
        }
        buf->data = grown;
        buf->capacity = capacity;
    }
    memcpy(buf->data + buf->size, data, size);
    buf->size += size;
}

void cu_buf_putc(CuBuf *buf, int c)
{
    cu_buf_put(buf, &(uint8_t){(uint8_t)c}, 1);
}

void cu_buf_puts(CuBuf *buf, const char *text)
{
    cu_buf_put(buf, text, strlen(text));
}

static size_t decimal_digits(uint64_t value, char *digits)
{
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    return count;
}

void cu_buf_put_u64(CuBuf *buf, uint64_t value)
{
    char digits[20];
    size_t count = decimal_digits(value, digits);
    while (count)
        cu_buf_putc(buf, digits[--count]);
}

void cu_buf_put_u64_width(CuBuf *buf, uint64_t value, size_t width)
{
    char digits[20];
    size_t count = decimal_digits(value, digits);
    for (size_t pad = count; pad < width; pad++)
        cu_buf_putc(buf, ' ');
    while (count)
        cu_buf_putc(buf, digits[--count]);
}

void cu_buf_put_i64(CuBuf *buf, int64_t value)
{
    if (value < 0) {
        cu_buf_putc(buf, '-');
        value = -(value + 1); // INT64_MIN stays representable
        cu_buf_put_u64(buf, (uint64_t)value + 1);
        return;
    }
    cu_buf_put_u64(buf, (uint64_t)value);
}

// ---- input and output -------------------------------------------------------

bool cu_view_file(int fd, size_t size, CuView *view)
{
    view->data = NULL;
    view->size = 0;
    view->mapped = false;
    view->heap = NULL;

    // A view is the unread suffix, not the whole file. This matters for stdin,
    // whose inherited offset may be nonzero and which can occur more than once
    // in a command's operand list.
    const off_t start = lseek(fd, 0, SEEK_CUR);
    if (start < 0)
        return false;
    if ((uint64_t)start > (uint64_t)size)
        return true; // a read at this offset would immediately return EOF
    if (size > (uint64_t)INT64_MAX) {
        errno = EOVERFLOW;
        return false;
    }
    const size_t remaining = size - (size_t)start;
    if (remaining == 0)
        return true;

    void *mapping = mmap(NULL, remaining, PROT_READ, MAP_PRIVATE, fd, start);
    if (mapping != MAP_FAILED) {
        if (lseek(fd, start + (off_t)remaining, SEEK_SET) < 0) {
            const int saved = errno;
            munmap(mapping, remaining);
            errno = saved;
            return false;
        }
        view->data = mapping;
        view->size = remaining;
        view->mapped = true;
        return true;
    }

    // Not mappable (including an unaligned inherited offset), or no room for
    // a mapping: fall back to a heap copy of the unread suffix.
    uint8_t *heap = malloc(remaining);
    if (!heap)
        return false; // ENOMEM from malloc
    size_t done = 0;
    while (done < remaining) {
        const ssize_t got = pread(fd, heap + done, remaining - done, start + (off_t)done);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            const int saved = errno;
            free(heap);
            errno = saved;
            return false;
        }
        if (got == 0)
            break; // the file shrank: expose what is there
        done += (size_t)got;
    }
    if (lseek(fd, start + (off_t)done, SEEK_SET) < 0) {
        const int saved = errno;
        free(heap);
        errno = saved;
        return false;
    }
    view->data = heap;
    view->size = done;
    view->heap = heap;
    return true;
}

void cu_view_release(CuView *view)
{
    if (view->mapped)
        munmap((void *)view->data, view->size);
    else
        free(view->heap);
    view->data = NULL;
    view->size = 0;
    view->mapped = false;
    view->heap = NULL;
}

CuCopyResult cu_write_all(int fd, const void *data, size_t size)
{
    const uint8_t *next = data;
    while (size > 0) {
        const ssize_t written = write(fd, next, size);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return CU_COPY_WRITE_FAILED;
        }
        if (written == 0) {
            errno = EIO;
            return CU_COPY_WRITE_FAILED;
        }
        next += written;
        size -= (size_t)written;
    }
    return CU_COPY_OK;
}

CuCopyResult cu_stream(int out, int in)
{
    uint8_t *buffer = cu_alloc(CU_IO_BYTES);
    CuCopyResult result = CU_COPY_OK;
    for (;;) {
        const ssize_t got = read(in, buffer, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            result = CU_COPY_READ_FAILED;
            break;
        }
        if (got == 0)
            break;
        result = cu_write_all(out, buffer, (size_t)got);
        if (result != CU_COPY_OK)
            break;
    }
    free(buffer);
    return result;
}

CuCopyResult cu_copy(int out, int in)
{
    struct stat info;
    if (fstat(in, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0) {
        CuView view;
        if (cu_view_file(in, (size_t)info.st_size, &view)) {
            CuCopyResult result = CU_COPY_OK;
            for (size_t offset = 0; offset < view.size && result == CU_COPY_OK; offset += CU_IO_BYTES) {
                const size_t remaining = view.size - offset;
                result = cu_write_all(out, view.data + offset, remaining < CU_IO_BYTES ? remaining : CU_IO_BYTES);
            }
            cu_view_release(&view);
            // cu_view_file consumed the suffix, just as a read loop would.
            return result;
        }
        // No view (unsupported mapping, no memory, a shrunken file): a read
        // loop reports the same content, or the same read error.
    }
    return cu_stream(out, in);
}

void cu_lines_init(CuLines *reader, int fd)
{
    reader->fd = fd;
    reader->chunk = cu_alloc(CU_IO_BYTES);
    reader->offset = 0;
    reader->used = 0;
}

int cu_lines_next(CuLines *reader, CuBuf *line, bool *newline)
{
    line->size = 0;
    if (!line->data) {
        line->data = cu_alloc(1);
        line->capacity = 1;
    }
    *newline = false;
    for (;;) {
        if (reader->offset == reader->used) {
            const ssize_t got = read(reader->fd, reader->chunk, CU_IO_BYTES);
            if (got < 0) {
                if (errno == EINTR)
                    continue;
                return -1;
            }
            if (got == 0)
                return line->size > 0 ? 1 : 0;
            reader->offset = 0;
            reader->used = (size_t)got;
        }
        const uint8_t *next = reader->chunk + reader->offset;
        const size_t left = reader->used - reader->offset;
        const uint8_t *found = memchr(next, '\n', left);
        const size_t size = found ? (size_t)(found - next) : left;
        cu_buf_put(line, next, size);
        reader->offset += size;
        if (found) {
            reader->offset++;
            *newline = true;
            return 1;
        }
    }
}

void cu_lines_destroy(CuLines *reader)
{
    free(reader->chunk);
    reader->chunk = NULL;
}

void cu_out_init(CuOut *out, int fd)
{
    out->fd = fd;
    out->data = cu_alloc(CU_IO_BYTES);
    out->used = 0;
}

bool cu_out_flush(CuOut *out)
{
    if (cu_write_all(out->fd, out->data, out->used) != CU_COPY_OK)
        return false;
    out->used = 0;
    return true;
}

bool cu_out_write(CuOut *out, const void *data, size_t size)
{
    if (size == 0)
        return true;
    if (size >= CU_IO_BYTES) {
        return cu_out_flush(out) && cu_write_all(out->fd, data, size) == CU_COPY_OK;
    }
    if (size > CU_IO_BYTES - out->used && !cu_out_flush(out))
        return false;
    memcpy(out->data + out->used, data, size);
    out->used += size;
    return true;
}

bool cu_out_putc(CuOut *out, int c)
{
    return cu_out_write(out, &(uint8_t){(uint8_t)c}, 1);
}

bool cu_out_puts(CuOut *out, const char *text)
{
    return cu_out_write(out, text, strlen(text));
}

bool cu_out_u64(CuOut *out, uint64_t value)
{
    char digits[20];
    size_t used = 0;
    do {
        digits[used++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    for (size_t i = used; i > 0; i--) {
        if (!cu_out_putc(out, digits[i - 1]))
            return false;
    }
    return true;
}

void cu_out_destroy(CuOut *out)
{
    free(out->data);
    out->data = NULL;
    out->used = 0;
}

// ---- numbers ----------------------------------------------------------------

bool cu_parse_u64(const char *text, uint64_t *out)
{
    if (*text < '0' || *text > '9')
        return false;
    uint64_t value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9')
            return false;
        const uint64_t digit = (uint64_t)(*text - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

bool cu_parse_i64(const char *text, int64_t *out)
{
    const bool negative = *text == '-';
    if (negative || *text == '+')
        text++;
    uint64_t magnitude;
    if (!cu_parse_u64(text, &magnitude))
        return false;
    const uint64_t limit = (uint64_t)INT64_MAX + (negative ? 1u : 0u);
    if (magnitude > limit)
        return false;
    *out = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude;
    return true;
}

bool cu_parse_double(const char *text, double *out)
{
    if (*text == '\0')
        return false;
    char *end;
    errno = 0;
    const double value = strtod(text, &end);
    if (end == text || *end != '\0' || errno == ERANGE)
        return false;
    *out = value;
    return true;
}

void cu_bad_number(const char *what, const char *text)
{
    cu_error("%s: '%s'", what, text);
    exit(2);
}
