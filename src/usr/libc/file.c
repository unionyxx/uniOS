#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "stdio.h"

struct UniFile
{
    int fd;
    uint32_t flags;
    uint8_t *buffer;
    size_t capacity;
    size_t pos;
    size_t len;
    int64_t position;
    int error;
    int eof;
    int has_unget;
    uint8_t unget;
    FILE *next;
};

enum
{
    FILE_READ = 1u << 0,
    FILE_WRITE = 1u << 1,
    FILE_APPEND = 1u << 2,
    FILE_UNBUFFERED = 1u << 3,
    FILE_LINE_BUFFERED = 1u << 4,
    FILE_STATIC = 1u << 5,
    FILE_LAST_READ = 1u << 6,
    FILE_LAST_WRITE = 1u << 7,
    FILE_BUFFER_OWNED = 1u << 8,
    FILE_CLOSED = 1u << 9,
};

static FILE g_stdout;
static FILE g_stderr;
static FILE g_stdin = {.fd = 0, .flags = FILE_READ | FILE_STATIC, .capacity = BUFSIZ, .next = &g_stdout};
static FILE g_stdout = {
    .fd = 1, .flags = FILE_WRITE | FILE_STATIC | FILE_UNBUFFERED, .capacity = BUFSIZ, .next = &g_stderr};
static FILE g_stderr = {.fd = 2, .flags = FILE_WRITE | FILE_STATIC | FILE_UNBUFFERED, .capacity = BUFSIZ};
FILE *stdin = &g_stdin;
FILE *stdout = &g_stdout;
FILE *stderr = &g_stderr;
static FILE *g_files = &g_stdin;
static bool g_stdout_mode_initialized;

static bool file_valid(FILE *file)
{
    if (file && (file->flags & FILE_CLOSED) == 0)
        return true;
    errno = EBADF;
    return false;
}

static void file_list_add(FILE *file)
{
    file->next = g_files;
    g_files = file;
}

static void file_list_remove(FILE *file)
{
    FILE **link = &g_files;
    while (*link) {
        if (*link == file) {
            *link = file->next;
            return;
        }
        link = &(*link)->next;
    }
}

static int file_ensure_buffer(FILE *file)
{
    if ((file->flags & FILE_UNBUFFERED) != 0 || file->buffer)
        return 0;
    if (file->capacity == 0)
        file->capacity = BUFSIZ;
    file->buffer = malloc(file->capacity);
    if (!file->buffer) {
        errno = ENOMEM;
        file->error = 1;
        return -1;
    }
    file->flags |= FILE_BUFFER_OWNED;
    return 0;
}

static int file_flush_output(FILE *file)
{
    size_t done = 0;
    while (done < file->pos) {
        const ssize_t written = write(file->fd, file->buffer + done, file->pos - done);
        if (written < 0) {
            const size_t remaining = file->pos - done;
            memmove(file->buffer, file->buffer + done, remaining);
            file->pos = remaining;
            file->error = 1;
            return -1;
        }
        if (written == 0) {
            const size_t remaining = file->pos - done;
            memmove(file->buffer, file->buffer + done, remaining);
            file->pos = remaining;
            errno = EIO;
            file->error = 1;
            return -1;
        }
        done += (size_t)written;
    }
    file->pos = 0;
    file->len = 0;
    return 0;
}

static int file_prepare_read(FILE *file)
{
    if (file == &g_stdin && (file->flags & (FILE_UNBUFFERED | FILE_LINE_BUFFERED)) == 0 && isatty(file->fd))
        file->flags |= FILE_LINE_BUFFERED;
    if (!file_valid(file) || (file->flags & FILE_READ) == 0) {
        errno = EBADF;
        return -1;
    }
    if ((file->flags & FILE_LAST_WRITE) != 0 && file_flush_output(file) != 0)
        return -1;
    if ((file->flags & FILE_LAST_WRITE) != 0) {
        file->pos = 0;
        file->len = 0;
    }
    file->flags &= ~FILE_LAST_WRITE;
    file->flags |= FILE_LAST_READ;
    if ((file->flags & (FILE_UNBUFFERED | FILE_LINE_BUFFERED)) != 0 && fflush(NULL) != 0)
        return -1;
    return 0;
}

static int file_prepare_write(FILE *file)
{
    if (file == &g_stdout && !g_stdout_mode_initialized) {
        g_stdout_mode_initialized = true;
        file->flags &= ~FILE_UNBUFFERED;
        if (isatty(file->fd))
            file->flags |= FILE_LINE_BUFFERED;
    }
    if (!file_valid(file) || (file->flags & FILE_WRITE) == 0) {
        errno = EBADF;
        return -1;
    }
    if ((file->flags & FILE_LAST_READ) != 0) {
        if (lseek(file->fd, file->position, SEEK_SET) < 0 && errno != ESPIPE) {
            file->error = 1;
            return -1;
        }
        file->pos = 0;
        file->len = 0;
        file->has_unget = 0;
    }
    if ((file->flags & FILE_APPEND) != 0) {
        const int64_t end = lseek(file->fd, 0, SEEK_END);
        if (end < 0) {
            file->error = 1;
            return -1;
        }
        file->position = end;
    }
    file->flags &= ~FILE_LAST_READ;
    file->flags |= FILE_LAST_WRITE;
    return 0;
}

static ssize_t file_write_direct(FILE *file, const uint8_t *data, size_t size)
{
    size_t done = 0;
    while (done < size) {
        const ssize_t written = write(file->fd, data + done, size - done);
        if (written < 0) {
            file->position += (int64_t)done;
            file->error = 1;
            return done != 0 ? (ssize_t)done : -1;
        }
        if (written == 0) {
            file->position += (int64_t)done;
            errno = EIO;
            file->error = 1;
            return done != 0 ? (ssize_t)done : -1;
        }
        done += (size_t)written;
    }
    file->position += (int64_t)done;
    return (ssize_t)done;
}

static int file_fill_input(FILE *file)
{
    if (file_ensure_buffer(file) != 0)
        return -1;
    const ssize_t got = read(file->fd, file->buffer, file->capacity);
    file->pos = 0;
    file->len = 0;
    if (got < 0) {
        file->error = 1;
        return -1;
    }
    if (got == 0) {
        file->eof = 1;
        return 0;
    }
    file->len = (size_t)got;
    return 1;
}

int fgetc(FILE *file)
{
    if (file_prepare_read(file) != 0)
        return EOF;
    if (file->has_unget) {
        file->has_unget = 0;
        file->position++;
        return file->unget;
    }
    if ((file->flags & FILE_UNBUFFERED) != 0) {
        uint8_t byte = 0;
        const ssize_t got = read(file->fd, &byte, 1);
        if (got == 1) {
            file->position++;
            return byte;
        }
        if (got == 0)
            file->eof = 1;
        else
            file->error = 1;
        return EOF;
    }
    if (file->pos == file->len && file_fill_input(file) <= 0)
        return EOF;
    file->position++;
    return file->buffer[file->pos++];
}

int getc(FILE *stream)
{
    return fgetc(stream);
}

int getchar(void)
{
    return fgetc(stdin);
}

int ungetc(int c, FILE *file)
{
    if (!file_valid(file) || (file->flags & FILE_READ) == 0 || c == EOF || file->has_unget) {
        errno = EINVAL;
        return EOF;
    }
    file->unget = (uint8_t)c;
    file->has_unget = 1;
    file->eof = 0;
    if (file->position > 0)
        file->position--;
    return (unsigned char)c;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *file)
{
    if (size == 0 || nmemb == 0)
        return 0;
    if (nmemb > SIZE_MAX / size) {
        errno = EOVERFLOW;
        return 0;
    }
    if (file_prepare_read(file) != 0)
        return 0;

    size_t remaining = size * nmemb;
    size_t done = 0;
    uint8_t *out = ptr;
    while (done < remaining) {
        if (file->has_unget) {
            out[done++] = file->unget;
            file->has_unget = 0;
            file->position++;
            continue;
        }
        if ((file->flags & FILE_UNBUFFERED) != 0) {
            const ssize_t got = read(file->fd, out + done, remaining - done);
            if (got <= 0) {
                if (got == 0)
                    file->eof = 1;
                else
                    file->error = 1;
                break;
            }
            file->position += got;
            done += (size_t)got;
            continue;
        }
        if (file->pos == file->len) {
            const size_t left = remaining - done;
            if (left >= file->capacity && file->capacity != 0) {
                const ssize_t got = read(file->fd, out + done, left);
                if (got <= 0) {
                    if (got == 0)
                        file->eof = 1;
                    else
                        file->error = 1;
                    break;
                }
                file->position += got;
                done += (size_t)got;
                continue;
            }
            if (file_fill_input(file) <= 0)
                break;
        }
        const size_t available = file->len - file->pos;
        const size_t chunk = available < remaining - done ? available : remaining - done;
        memcpy(out + done, file->buffer + file->pos, chunk);
        file->pos += chunk;
        file->position += (int64_t)chunk;
        done += chunk;
    }
    return done / size;
}

int fputc(int c, FILE *file)
{
    if (file_prepare_write(file) != 0)
        return EOF;
    const uint8_t byte = (uint8_t)c;
    if ((file->flags & FILE_UNBUFFERED) != 0) {
        return file_write_direct(file, &byte, 1) == 1 ? byte : EOF;
    }
    if (file_ensure_buffer(file) != 0)
        return EOF;
    if (file->pos == file->capacity && file_flush_output(file) != 0)
        return EOF;
    file->buffer[file->pos++] = byte;
    file->len = file->pos;
    file->position++;
    if ((file->flags & FILE_LINE_BUFFERED) != 0 && byte == '\n' && file_flush_output(file) != 0)
        return EOF;
    return byte;
}

int putc(int c, FILE *stream)
{
    return fputc(c, stream);
}

int putchar(int c)
{
    return fputc(c, stdout);
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *file)
{
    if (size == 0 || nmemb == 0)
        return 0;
    if (nmemb > SIZE_MAX / size) {
        errno = EOVERFLOW;
        return 0;
    }
    if (file_prepare_write(file) != 0)
        return 0;

    size_t remaining = size * nmemb;
    size_t done = 0;
    const uint8_t *data = ptr;
    while (done < remaining) {
        if ((file->flags & FILE_UNBUFFERED) != 0) {
            const ssize_t written = file_write_direct(file, data + done, remaining - done);
            if (written < 0)
                break;
            done += (size_t)written;
            continue;
        }
        if (file_ensure_buffer(file) != 0)
            break;
        if (file->pos == file->capacity && file_flush_output(file) != 0)
            break;
        const size_t space = file->capacity - file->pos;
        const size_t chunk = space < remaining - done ? space : remaining - done;
        if (chunk == 0)
            continue;
        if (chunk == file->capacity && file->pos == 0) {
            const ssize_t written = file_write_direct(file, data + done, remaining - done);
            if (written < 0)
                break;
            done += (size_t)written;
            continue;
        }
        memcpy(file->buffer + file->pos, data + done, chunk);
        file->pos += chunk;
        file->len = file->pos;
        file->position += (int64_t)chunk;
        if ((file->flags & FILE_LINE_BUFFERED) != 0) {
            for (size_t i = done + chunk; i > done; i--) {
                if (data[i - 1] == '\n') {
                    if (file_flush_output(file) != 0)
                        return done / size;
                    break;
                }
            }
        }
        done += chunk;
    }
    return done / size;
}

char *fgets(char *s, int size, FILE *file)
{
    if (!s || size <= 0) {
        errno = EINVAL;
        return NULL;
    }
    int done = 0;
    while (done + 1 < size) {
        const int c = fgetc(file);
        if (c == EOF)
            break;
        s[done++] = (char)c;
        if (c == '\n')
            break;
    }
    if (done == 0)
        return NULL;
    s[done] = '\0';
    return s;
}

int fputs(const char *s, FILE *file)
{
    if (!s) {
        errno = EINVAL;
        return EOF;
    }
    const size_t len = strlen(s);
    return fwrite(s, 1, len, file) == len ? 0 : EOF;
}

int puts(const char *s)
{
    if (fputs(s, stdout) != 0 || fputc('\n', stdout) == EOF)
        return EOF;
    return 0;
}

int fflush(FILE *file)
{
    if (!file) {
        int result = 0;
        for (FILE *it = g_files; it; it = it->next) {
            if ((it->flags & FILE_CLOSED) == 0 && fflush(it) != 0)
                result = EOF;
        }
        return result;
    }
    if (!file_valid(file))
        return EOF;
    if ((file->flags & FILE_LAST_WRITE) != 0 || file->pos != 0)
        return file_flush_output(file);
    if ((file->flags & FILE_LAST_READ) != 0) {
        if (lseek(file->fd, file->position, SEEK_SET) < 0 && errno != ESPIPE) {
            file->error = 1;
            return EOF;
        }
        file->pos = 0;
        file->len = 0;
        file->has_unget = 0;
    }
    return 0;
}

int fseek(FILE *file, off_t offset, int whence)
{
    if (!file_valid(file) || (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)) {
        errno = EINVAL;
        return -1;
    }
    if ((file->flags & FILE_LAST_WRITE) != 0 && file_flush_output(file) != 0)
        return -1;
    int64_t base = 0;
    if (whence == SEEK_CUR)
        base = file->position;
    else if (whence == SEEK_END) {
        base = lseek(file->fd, 0, SEEK_END);
        if (base < 0)
            return -1;
    }
    if ((offset > 0 && base > INT64_MAX - offset) || (offset < 0 && base < INT64_MIN - offset))
        return -1;
    const int64_t target = base + offset;
    if (target < 0 || lseek(file->fd, target, SEEK_SET) != target)
        return -1;
    file->position = target;
    file->pos = 0;
    file->len = 0;
    file->has_unget = 0;
    file->eof = 0;
    file->flags &= ~(FILE_LAST_READ | FILE_LAST_WRITE);
    return 0;
}

off_t ftell(FILE *file)
{
    if (!file_valid(file))
        return -1;
    return file->position;
}

void rewind(FILE *file)
{
    (void)fseek(file, 0, SEEK_SET);
    if (file_valid(file))
        file->error = 0;
}

int fgetpos(FILE *file, fpos_t *pos)
{
    if (!file_valid(file) || !pos) {
        errno = EINVAL;
        return -1;
    }
    *pos = file->position;
    return 0;
}

int fsetpos(FILE *file, const fpos_t *pos)
{
    if (!pos) {
        errno = EINVAL;
        return -1;
    }
    return fseek(file, *pos, SEEK_SET);
}

int feof(FILE *file)
{
    return file_valid(file) ? file->eof : 1;
}

int ferror(FILE *file)
{
    return file_valid(file) ? file->error : 1;
}

void clearerr(FILE *file)
{
    if (!file_valid(file))
        return;
    file->error = 0;
    file->eof = 0;
}

int fileno(FILE *file)
{
    if (!file_valid(file))
        return -1;
    return file->fd;
}

int remove(const char *path)
{
    struct stat info;
    if (lstat(path, &info) != 0)
        return -1;
    return S_ISDIR(info.st_mode) ? rmdir(path) : unlink(path);
}

static int parse_mode(const char *mode, uint32_t *flags, int *open_flags)
{
    if (!mode || !mode[0])
        return -1;
    uint32_t out = 0;
    int oflags = 0;
    bool plus = false;
    bool cloexec = false;
    bool exclusive = false;
    for (const char *p = mode + 1; *p; p++) {
        if (*p == '+')
            plus = true;
        else if (*p == 'e')
            cloexec = true;
        else if (*p == 'x')
            exclusive = true;
        else if (*p != 'b')
            return -1;
    }
    switch (mode[0]) {
        case 'r':
            out = plus ? FILE_READ | FILE_WRITE : FILE_READ;
            oflags = plus ? O_RDWR : O_RDONLY;
            break;
        case 'w':
            out = plus ? FILE_READ | FILE_WRITE : FILE_WRITE;
            oflags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
            break;
        case 'a':
            out = (plus ? FILE_READ | FILE_WRITE : FILE_WRITE) | FILE_APPEND;
            oflags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
            break;
        default:
            return -1;
    }
    if (exclusive) {
        if (mode[0] == 'r')
            return -1;
        oflags |= O_EXCL;
    }
    if (cloexec)
        oflags |= O_CLOEXEC;
    *flags = out;
    *open_flags = oflags;
    return 0;
}

static void file_set_initial_position(FILE *file)
{
    if ((file->flags & FILE_APPEND) != 0) {
        const int64_t end = lseek(file->fd, 0, SEEK_END);
        file->position = end >= 0 ? end : 0;
    } else {
        const int64_t current = lseek(file->fd, 0, SEEK_CUR);
        file->position = current >= 0 ? current : 0;
    }
}

static FILE *file_alloc(int fd, uint32_t flags)
{
    FILE *file = calloc(1, sizeof(*file));
    if (!file) {
        errno = ENOMEM;
        return NULL;
    }
    file->fd = fd;
    file->flags = flags;
    file->capacity = BUFSIZ;
    file_set_initial_position(file);
    file_list_add(file);
    return file;
}

int mkstemp(char *path_template)
{
    if (!path_template) {
        errno = EINVAL;
        return -1;
    }
    const size_t length = strlen(path_template);
    if (length < 6 || memcmp(path_template + length - 6, "XXXXXX", 6) != 0) {
        errno = EINVAL;
        return -1;
    }
    char *suffix = path_template + length - 6;
    uint64_t state = get_ticks() ^ ((uint64_t)(uint32_t)getpid() << 32) ^ (uint64_t)(uintptr_t)path_template;
    uint64_t random = 0;
    if (getrandom(&random, sizeof(random)) == (ssize_t)sizeof(random))
        state ^= random;

    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (unsigned int attempt = 0; attempt < 128; attempt++) {
        // SplitMix64 advances even when getrandom was unavailable.
        state += 0x9e3779b97f4a7c15ULL;
        uint64_t value = state;
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        value ^= value >> 31;
        for (size_t i = 0; i < 6; i++) {
            suffix[i] = alphabet[value % 62];
            value /= 62;
        }

        const int fd = open(path_template, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd >= 0)
            return fd;
        if (errno != EEXIST)
            return -1;
    }
    errno = EEXIST;
    return -1;
}

FILE *fdopen(int fd, const char *mode)
{
    uint32_t flags = 0;
    int open_flags = 0;
    if (fd < 0 || parse_mode(mode, &flags, &open_flags) != 0) {
        errno = EINVAL;
        return NULL;
    }
    if (fcntl(fd, F_GETFL) < 0)
        return NULL;
    if ((flags & FILE_APPEND) != 0) {
        const int current = fcntl(fd, F_GETFL);
        if (current >= 0)
            (void)fcntl(fd, F_SETFL, current | O_APPEND);
    }
    FILE *file = file_alloc(fd, flags);
    if (!file)
        errno = ENOMEM;
    return file;
}

FILE *fopen(const char *path, const char *mode)
{
    uint32_t flags = 0;
    int open_flags = 0;
    if (!path || parse_mode(mode, &flags, &open_flags) != 0) {
        errno = EINVAL;
        return NULL;
    }
    const int fd = open(path, open_flags, 0666);
    if (fd < 0)
        return NULL;
    FILE *file = file_alloc(fd, flags);
    if (file)
        return file;
    const int error = errno;
    close(fd);
    errno = error;
    return NULL;
}

FILE *freopen(const char *path, const char *mode, FILE *file)
{
    if (!file_valid(file))
        return NULL;

    const uint32_t static_flag = file->flags & FILE_STATIC;
    if ((file->flags & FILE_LAST_WRITE) != 0)
        (void)file_flush_output(file);
    /* freopen closes the old file first and ignores flush/close failures. */
    (void)close(file->fd);
    if ((file->flags & FILE_BUFFER_OWNED) != 0)
        free(file->buffer);

    file->fd = -1;
    file->flags = static_flag | FILE_CLOSED;
    file->buffer = NULL;
    file->capacity = BUFSIZ;
    file->pos = 0;
    file->len = 0;
    file->position = 0;
    file->error = 0;
    file->eof = 0;
    file->has_unget = 0;
    if (file == &g_stdout)
        g_stdout_mode_initialized = false;

    uint32_t flags = 0;
    int open_flags = 0;
    if (!path) {
        errno = ENOTSUP;
        return NULL;
    }
    if (parse_mode(mode, &flags, &open_flags) != 0) {
        errno = EINVAL;
        return NULL;
    }
    const int fd = open(path, open_flags, 0666);
    if (fd < 0)
        return NULL;

    file->fd = fd;
    file->flags = static_flag | flags;
    if (file == &g_stderr)
        file->flags |= FILE_UNBUFFERED;
    file_set_initial_position(file);
    return file;
}

FILE *tmpfile(void)
{
    const int fd = memfd_create("tmpfile", MFD_CLOEXEC);
    if (fd < 0)
        return NULL;
    FILE *file = fdopen(fd, "w+");
    if (file)
        return file;
    const int error = errno;
    close(fd);
    errno = error;
    return NULL;
}

int fclose(FILE *file)
{
    if (!file_valid(file))
        return EOF;
    int result = 0;
    if ((file->flags & FILE_LAST_WRITE) != 0 || file->pos != 0) {
        if (file_flush_output(file) != 0)
            result = EOF;
    }
    int error = errno;
    if (close(file->fd) != 0) {
        if (result == 0)
            error = errno;
        result = EOF;
    }
    file_list_remove(file);
    file->flags |= FILE_CLOSED;
    if ((file->flags & FILE_BUFFER_OWNED) != 0)
        free(file->buffer);
    if ((file->flags & FILE_STATIC) == 0)
        free(file);
    if (result != 0)
        errno = error;
    return result;
}

int setvbuf(FILE *file, char *buffer, int mode, size_t size)
{
    if (!file_valid(file) || (mode != _IOFBF && mode != _IOLBF && mode != _IONBF) ||
        (file->flags & (FILE_LAST_READ | FILE_LAST_WRITE)) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (size == 0)
        mode = _IONBF;
    if (file == &g_stdout)
        g_stdout_mode_initialized = true;
    if ((file->flags & FILE_BUFFER_OWNED) != 0)
        free(file->buffer);
    file->buffer = (uint8_t *)buffer;
    file->capacity = buffer ? size : (size ? size : BUFSIZ);
    file->pos = 0;
    file->len = 0;
    file->flags &= ~(FILE_UNBUFFERED | FILE_LINE_BUFFERED | FILE_BUFFER_OWNED);
    if (mode == _IONBF)
        file->flags |= FILE_UNBUFFERED;
    else if (mode == _IOLBF)
        file->flags |= FILE_LINE_BUFFERED;
    return 0;
}

void setbuf(FILE *file, char *buffer)
{
    (void)setvbuf(file, buffer, buffer ? _IOFBF : _IONBF, BUFSIZ);
}

int vfprintf(FILE *file, const char *format, va_list ap)
{
    if (!format) {
        errno = EINVAL;
        return -1;
    }
    char buffer[1024];
    va_list copy;
    va_copy(copy, ap);
    const int needed = vsnprintf(buffer, sizeof(buffer), format, copy);
    va_end(copy);
    if (needed < 0)
        return -1;
    if ((size_t)needed < sizeof(buffer))
        return fwrite(buffer, 1, (size_t)needed, file) == (size_t)needed ? needed : -1;

    char *large = malloc((size_t)needed + 1);
    if (!large) {
        errno = ENOMEM;
        return -1;
    }
    va_copy(copy, ap);
    const int formatted = vsnprintf(large, (size_t)needed + 1, format, copy);
    va_end(copy);
    const int result = formatted == needed && fwrite(large, 1, (size_t)needed, file) == (size_t)needed ? needed : -1;
    free(large);
    return result;
}

int fprintf(FILE *file, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    const int result = vfprintf(file, format, ap);
    va_end(ap);
    return result;
}

void perror(const char *s)
{
    const char *message = strerror(errno);
    if (s && *s)
        fprintf(stderr, "%s: %s\n", s, message);
    else
        fprintf(stderr, "%s\n", message);
}
