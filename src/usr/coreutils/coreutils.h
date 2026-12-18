#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

// Commands read options with getopt and start at optind.
#include <getopt.h>

// The native uniOS core utilities are one program staged under many names: a
// command is selected by the file name it was invoked as, or by its first
// argument when it is run as "coreutils".
//
// Every command follows the same conventions:
// - A usage error prints "usage: <name> <synopsis>" on standard error and
//   exits with status 2.
// - A failure prints "<name>: <operand>: <reason>" on standard error and makes
//   the exit status 1; the command carries on with its remaining work.
// - --help and --version are answered before the command runs.

struct stat;

typedef int (*CoreutilMain)(int argc, char **argv);

typedef struct
{
    const char *name;
    const char *synopsis; // what follows the name on the usage line
    const char *brief;
    CoreutilMain run;
} Coreutil;

#define COREUTIL_COMMAND(name) int coreutil_##name(int argc, char **argv)

COREUTIL_COMMAND(base64);
COREUTIL_COMMAND(basename);
COREUTIL_COMMAND(cat);
COREUTIL_COMMAND(chmod);
COREUTIL_COMMAND(chown);
COREUTIL_COMMAND(clear);
COREUTIL_COMMAND(cp);
COREUTIL_COMMAND(cut);
COREUTIL_COMMAND(date);
COREUTIL_COMMAND(dd);
COREUTIL_COMMAND(df);
COREUTIL_COMMAND(dirname);
COREUTIL_COMMAND(du);
COREUTIL_COMMAND(echo);
COREUTIL_COMMAND(env);
COREUTIL_COMMAND(false);
COREUTIL_COMMAND(find);
COREUTIL_COMMAND(grep);
COREUTIL_COMMAND(head);
COREUTIL_COMMAND(id);
COREUTIL_COMMAND(ln);
COREUTIL_COMMAND(ls);
COREUTIL_COMMAND(mkdir);
COREUTIL_COMMAND(mv);
COREUTIL_COMMAND(pwd);
COREUTIL_COMMAND(rm);
COREUTIL_COMMAND(sed);
COREUTIL_COMMAND(seq);
COREUTIL_COMMAND(sleep);
COREUTIL_COMMAND(sort);
COREUTIL_COMMAND(tail);
COREUTIL_COMMAND(tee);
COREUTIL_COMMAND(test);
COREUTIL_COMMAND(touch);
COREUTIL_COMMAND(tr);
COREUTIL_COMMAND(true);
COREUTIL_COMMAND(uname);
COREUTIL_COMMAND(uniq);
COREUTIL_COMMAND(wc);
COREUTIL_COMMAND(xargs);

// ---- diagnostics ------------------------------------------------------------

// The command name every diagnostic starts with.
extern const char *cu_prog;

// Prints "<name>: <message>" on standard error.
void cu_error(const char *format, ...) __attribute__((format(printf, 1, 2)));
// Prints "<name>: <operand>: <strerror(errno)>" on standard error.
void cu_fail(const char *operand);
// Prints the usage line and exits with status 2.
void cu_usage(const char *synopsis) __attribute__((noreturn));
// getopt with the suite's diagnostics: an unknown option or a missing option
// argument is reported and the command exits with status 2.
int cu_getopt(int argc, char *const argv[], const char *optstring, const char *synopsis);

// ---- memory -----------------------------------------------------------------

// Aborts the command with an out-of-memory diagnostic.
void *cu_alloc(size_t size);

// A growable byte buffer for building output without stdio.
typedef struct
{
    uint8_t *data;
    size_t size;
    size_t capacity;
} CuBuf;

void cu_buf_put(CuBuf *buf, const void *data, size_t size);
void cu_buf_putc(CuBuf *buf, int c);
void cu_buf_puts(CuBuf *buf, const char *text);
// Appends `value` in decimal, or right-aligned in `width` columns.
void cu_buf_put_u64(CuBuf *buf, uint64_t value);
void cu_buf_put_u64_width(CuBuf *buf, uint64_t value, size_t width);
void cu_buf_put_i64(CuBuf *buf, int64_t value);

// ---- input and output -------------------------------------------------------

#define CU_IO_BYTES (64u * 1024u)

// A read-only view of an open regular file: the shared file mapping when the
// file supports mmap (no copy at all), otherwise a heap copy of its first
// `size` bytes.
typedef struct
{
    const uint8_t *data;
    size_t size;
    bool mapped;
    void *heap;
} CuView;

bool cu_view_file(int fd, size_t size, CuView *view);
void cu_view_release(CuView *view);

typedef enum
{
    CU_COPY_OK,
    CU_COPY_READ_FAILED,
    CU_COPY_WRITE_FAILED
} CuCopyResult;

// Writes all of `data`, retrying partial writes and EINTR.
CuCopyResult cu_write_all(int fd, const void *data, size_t size);
// Streams `in` to `out` in CU_IO_BYTES chunks until end of file.
CuCopyResult cu_stream(int out, int in);
// Copies `in` to `out`: a regular file goes through its mapping when it can
// (one copy instead of two), everything else streams.
CuCopyResult cu_copy(int out, int in);

// Incremental, arbitrary-length input lines. Newlines are removed and reported
// separately, so a final unterminated line stays distinguishable from an empty
// one. cu_lines_next returns 1 for a line, 0 at EOF and -1 for a read error.
typedef struct
{
    int fd;
    uint8_t *chunk;
    size_t offset;
    size_t used;
} CuLines;

void cu_lines_init(CuLines *reader, int fd);
int cu_lines_next(CuLines *reader, CuBuf *line, bool *newline);
void cu_lines_destroy(CuLines *reader);

// A 64 KiB buffered descriptor writer for filters that emit line by line.
typedef struct
{
    int fd;
    uint8_t *data;
    size_t used;
} CuOut;

void cu_out_init(CuOut *out, int fd);
bool cu_out_flush(CuOut *out);
bool cu_out_write(CuOut *out, const void *data, size_t size);
bool cu_out_putc(CuOut *out, int c);
bool cu_out_puts(CuOut *out, const char *text);
bool cu_out_u64(CuOut *out, uint64_t value);
void cu_out_destroy(CuOut *out);

// ---- paths and file trees -----------------------------------------------------

#define CU_PATH_MAX 512
#define CU_TREE_MAX_DEPTH 12

// Component extraction and joining without silent truncation. False means the
// result does not fit and errno is ENAMETOOLONG.
bool cu_path_base(char *out, size_t capacity, const char *path);
bool cu_path_join(char *out, size_t capacity, const char *base, const char *name);
bool cu_path_normalize(char *out, size_t capacity, const char *path);
bool cu_path_within(const char *child, const char *parent);
bool cu_same_file(const char *a_path, const char *b_path, const struct stat *a, const struct stat *b);
bool cu_target_path(char *out, size_t capacity, const char *source, const char *target, bool target_directory);
// Copies one file or directory tree. `preserve` keeps modes and times; `force`
// lets cp -f unlink a destination that cannot be opened for writing.
bool cu_copy_entry(const char *source, const char *destination, bool preserve, bool force, unsigned int depth);
// Removes one file or tree. `force` ignores an operand that has disappeared.
bool cu_remove_entry(const char *path, bool recursive, bool force, unsigned int depth);
// Applies an attribute operation pre-order to one path or an entire tree.
typedef bool (*CuPathAction)(const char *path, void *context);
bool cu_apply_tree(const char *path, bool recursive, unsigned int depth, CuPathAction action, void *context);

// ---- numbers ----------------------------------------------------------------

// Decimal digits only; false on any other character or on overflow.
bool cu_parse_u64(const char *text, uint64_t *out);
bool cu_parse_i64(const char *text, int64_t *out);
// A non-negative decimal number, optionally fractional.
bool cu_parse_double(const char *text, double *out);
// Prints "<name>: <what>: '<text>'" and exits with status 2.
void cu_bad_number(const char *what, const char *text) __attribute__((noreturn));
