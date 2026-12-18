#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-cdu] [-f fields] [-s chars] [input [output]]";

typedef struct
{
    bool counts;
    bool repeated;
    bool unique;
    uint64_t fields;
    uint64_t bytes;
} Options;

typedef struct
{
    size_t offset;
    size_t length;
} Key;

static Key line_key(const CuBuf *line, const Options *options)
{
    size_t position = 0;
    for (uint64_t field = 0; field < options->fields && position < line->size; field++) {
        while (position < line->size && (line->data[position] == ' ' || line->data[position] == '\t'))
            position++;
        while (position < line->size && line->data[position] != ' ' && line->data[position] != '\t')
            position++;
    }
    while (position < line->size && (line->data[position] == ' ' || line->data[position] == '\t'))
        position++;
    const uint64_t left = line->size - position;
    const size_t skip = options->bytes > left ? (size_t)left : (size_t)options->bytes;
    position += skip;
    return (Key){position, line->size - position};
}

static bool same_line(const CuBuf *a, const Key *a_key, const CuBuf *b, const Key *b_key)
{
    return a_key->length == b_key->length &&
           (a_key->length == 0 || memcmp(a->data + a_key->offset, b->data + b_key->offset, a_key->length) == 0);
}

static bool emit_group(CuOut *out, const Options *options, const CuBuf *line, bool newline, uint64_t count)
{
    if (options->repeated && options->unique)
        return true;
    if (options->repeated && count < 2)
        return true;
    if (options->unique && count != 1)
        return true;
    if (options->counts) {
        CuBuf prefix = {0};
        cu_buf_put_u64_width(&prefix, count, 7);
        cu_buf_putc(&prefix, ' ');
        const bool ok = cu_out_write(out, prefix.data, prefix.size);
        free(prefix.data);
        if (!ok)
            return false;
    }
    return cu_out_write(out, line->data, line->size) && (!newline || cu_out_putc(out, '\n'));
}

static bool unique_stream(int input, int output, const Options *options)
{
    CuLines reader;
    cu_lines_init(&reader, input);
    CuOut out;
    cu_out_init(&out, output);
    CuBuf current = {0};
    bool current_newline;
    int result = cu_lines_next(&reader, &current, &current_newline);
    bool ok = true;
    if (result > 0) {
        Key current_key = line_key(&current, options);
        uint64_t count = 1;
        CuBuf next = {0};
        bool next_newline;
        while ((result = cu_lines_next(&reader, &next, &next_newline)) > 0) {
            const Key next_key = line_key(&next, options);
            if (same_line(&current, &current_key, &next, &next_key)) {
                count++;
                continue;
            }
            if (!emit_group(&out, options, &current, current_newline, count)) {
                ok = false;
                break;
            }
            free(current.data);
            current = next;
            current_key = next_key;
            current_newline = next_newline;
            memset(&next, 0, sizeof(next));
            count = 1;
        }
        if (ok && !emit_group(&out, options, &current, current_newline, count))
            ok = false;
        free(next.data);
    }
    if (result < 0) {
        cu_fail("input");
        ok = false;
    }
    if (!cu_out_flush(&out)) {
        cu_fail("output");
        ok = false;
    }
    free(current.data);
    cu_out_destroy(&out);
    cu_lines_destroy(&reader);
    return ok;
}

COREUTIL_COMMAND(uniq)
{
    Options options = {0};
    int option;
    while ((option = cu_getopt(argc, argv, "cdf:s:u", synopsis)) != -1) {
        if (option == 'c')
            options.counts = true;
        else if (option == 'd')
            options.repeated = true;
        else if (option == 'u')
            options.unique = true;
        else if (option == 'f') {
            if (!cu_parse_u64(optarg, &options.fields))
                cu_bad_number("field count", optarg);
        } else if (!cu_parse_u64(optarg, &options.bytes)) {
            cu_bad_number("byte count", optarg);
        }
    }
    if (argc - optind > 2)
        cu_usage(synopsis);

    const char *input_path = optind < argc ? argv[optind] : "-";
    const char *output_path = optind + 1 < argc ? argv[optind + 1] : "-";
    const bool input_stdin = strcmp(input_path, "-") == 0;
    const bool output_stdout = strcmp(output_path, "-") == 0;
    const int input = input_stdin ? STDIN_FILENO : open(input_path, O_RDONLY);
    if (input < 0) {
        cu_fail(input_path);
        return 1;
    }

    if (!output_stdout) {
        struct stat in_info;
        struct stat out_info;
        if (fstat(input, &in_info) == 0 && stat(output_path, &out_info) == 0 && in_info.st_dev == out_info.st_dev &&
            in_info.st_ino == out_info.st_ino) {
            cu_error("%s and %s are the same file", input_path, output_path);
            if (!input_stdin)
                close(input);
            return 1;
        }
    }
    const int output = output_stdout ? STDOUT_FILENO : open(output_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (output < 0) {
        cu_fail(output_path);
        if (!input_stdin)
            close(input);
        return 1;
    }
    const bool ok = unique_stream(input, output, &options);
    if (!input_stdin)
        close(input);
    if (!output_stdout && close(output) != 0) {
        cu_fail(output_path);
        return 1;
    }
    return ok ? 0 : 1;
}
