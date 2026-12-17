#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] =
    "[if=file] [of=file] [ibs=n] [obs=n] [bs=n] [count=n] [skip=n] [seek=n] [conv=notrunc] [status=none]";

typedef struct
{
    const char *input_path;
    const char *output_path;
    uint64_t ibs;
    uint64_t obs;
    uint64_t count;
    uint64_t skip;
    uint64_t seek;
    bool have_count;
    bool no_trunc;
    bool quiet;
} DdOptions;

static bool multiply(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0 && b > UINT64_MAX / a)
        return false;
    *out = a * b;
    return true;
}

static bool number_atom(const char **text, uint64_t *out)
{
    const char *p = *text;
    if (*p < '0' || *p > '9')
        return false;
    uint64_t value = 0;
    while (*p >= '0' && *p <= '9') {
        const uint64_t digit = (uint64_t)(*p++ - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    uint64_t scale = 1;
    if (*p == 'b')
        scale = 512;
    else if (*p == 'k')
        scale = 1024;
    else if (*p == 'm')
        scale = (uint64_t)1024 * 1024;
    else if (*p == 'g')
        scale = (uint64_t)1024 * 1024 * 1024;
    if (scale != 1)
        p++;
    if (!multiply(value, scale, &value))
        return false;
    *text = p;
    *out = value;
    return true;
}

static bool dd_number(const char *text, uint64_t *out)
{
    uint64_t value;
    if (!number_atom(&text, &value))
        return false;
    if (*text == 'x' || *text == 'X') {
        text++;
        uint64_t right;
        if (!number_atom(&text, &right) || !multiply(value, right, &value))
            return false;
    }
    if (*text != '\0')
        return false;
    *out = value;
    return true;
}

static bool value_for(const char *argument, uint64_t *out)
{
    const char *equals = strchr(argument, '=');
    return equals && dd_number(equals + 1, out);
}

static int bad_value(const char *argument)
{
    const char *equals = strchr(argument, '=');
    if (!equals) {
        cu_error("unknown operand: %s", argument);
        return 2;
    }
    cu_bad_number(argument, equals + 1);
}

static bool skip_input(int fd, const DdOptions *options, uint8_t *buffer)
{
    uint64_t bytes;
    if (!multiply(options->skip, options->ibs, &bytes) || bytes > INT64_MAX) {
        errno = EOVERFLOW;
        cu_fail("skip");
        return false;
    }
    if (lseek(fd, (off_t)bytes, SEEK_SET) >= 0)
        return true;
    if (errno != ESPIPE) {
        cu_fail("skip");
        return false;
    }

    uint64_t left = bytes;
    while (left != 0) {
        const size_t wanted = left < options->ibs ? (size_t)left : (size_t)options->ibs;
        const ssize_t got = read(fd, buffer, wanted);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            cu_fail("skip");
            return false;
        }
        if (got == 0)
            break; // skipping beyond a pipe's end is not an error
        left -= (uint64_t)got;
    }
    return true;
}

static void print_records(const DdOptions *options, uint64_t full_in, uint64_t partial_in, uint64_t full_out,
                          uint64_t partial_out)
{
    if (options->quiet)
        return;
    fprintf(stderr, "%llu+%llu records in\n", (unsigned long long)full_in, (unsigned long long)partial_in);
    fprintf(stderr, "%llu+%llu records out\n", (unsigned long long)full_out, (unsigned long long)partial_out);
}

COREUTIL_COMMAND(dd)
{
    DdOptions options = {.ibs = 512, .obs = 512};
    for (int i = 1; i < argc; i++) {
        const char *argument = argv[i];
        uint64_t value;
        if (strncmp(argument, "if=", 3) == 0)
            options.input_path = argument + 3;
        else if (strncmp(argument, "of=", 3) == 0)
            options.output_path = argument + 3;
        else if (strcmp(argument, "conv=notrunc") == 0)
            options.no_trunc = true;
        else if (strcmp(argument, "status=none") == 0)
            options.quiet = true;
        else if (strcmp(argument, "status=default") == 0)
            options.quiet = false;
        else if (strncmp(argument, "bs=", 3) == 0 && value_for(argument, &value)) {
            options.ibs = value;
            options.obs = value;
        } else if (strncmp(argument, "ibs=", 4) == 0 && value_for(argument, &value))
            options.ibs = value;
        else if (strncmp(argument, "obs=", 4) == 0 && value_for(argument, &value))
            options.obs = value;
        else if (strncmp(argument, "count=", 6) == 0 && value_for(argument, &value)) {
            options.count = value;
            options.have_count = true;
        } else if (strncmp(argument, "skip=", 5) == 0 && value_for(argument, &value))
            options.skip = value;
        else if (strncmp(argument, "seek=", 5) == 0 && value_for(argument, &value))
            options.seek = value;
        else
            return bad_value(argument);
    }
    if (options.ibs == 0 || options.ibs > SIZE_MAX)
        cu_bad_number("input block size", "0");
    if (options.obs == 0 || options.obs > SIZE_MAX)
        cu_bad_number("output block size", "0");

    int input = STDIN_FILENO;
    if (options.input_path) {
        input = open(options.input_path, O_RDONLY);
        if (input < 0) {
            cu_fail(options.input_path);
            return 1;
        }
    }
    int output = STDOUT_FILENO;
    if (options.output_path) {
        output = open(options.output_path, O_WRONLY | O_CREAT | (options.no_trunc ? 0 : O_TRUNC), 0666);
        if (output < 0) {
            cu_fail(options.output_path);
            if (options.input_path)
                close(input);
            return 1;
        }
    }

    uint8_t *input_buffer = cu_alloc((size_t)options.ibs);
    uint8_t *output_buffer = cu_alloc((size_t)options.obs);
    int status = 0;
    uint64_t full_in = 0, partial_in = 0, full_out = 0, partial_out = 0;
    size_t output_used = 0;

    if (!skip_input(input, &options, input_buffer))
        status = 1;
    if (status == 0 && options.seek != 0) {
        uint64_t bytes;
        if (!multiply(options.seek, options.obs, &bytes) || bytes > INT64_MAX) {
            errno = EOVERFLOW;
            cu_fail("seek");
            status = 1;
        } else if (lseek(output, (off_t)bytes, SEEK_SET) < 0) {
            cu_fail("seek");
            status = 1;
        }
    }

    while (status == 0 && (!options.have_count || full_in + partial_in < options.count)) {
        const ssize_t got = read(input, input_buffer, (size_t)options.ibs);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            cu_fail(options.input_path ? options.input_path : "stdin");
            status = 1;
            break;
        }
        if (got == 0)
            break;
        if ((uint64_t)got == options.ibs)
            full_in++;
        else
            partial_in++;

        size_t offset = 0;
        while (offset < (size_t)got) {
            const size_t room = (size_t)options.obs - output_used;
            const size_t left = (size_t)got - offset;
            const size_t chunk = left < room ? left : room;
            memcpy(output_buffer + output_used, input_buffer + offset, chunk);
            output_used += chunk;
            offset += chunk;
            if (output_used != (size_t)options.obs)
                continue;
            if (cu_write_all(output, output_buffer, output_used) != CU_COPY_OK) {
                cu_fail(options.output_path ? options.output_path : "stdout");
                status = 1;
                break;
            }
            full_out++;
            output_used = 0;
        }
    }
    if (status == 0 && output_used != 0) {
        if (cu_write_all(output, output_buffer, output_used) != CU_COPY_OK) {
            cu_fail(options.output_path ? options.output_path : "stdout");
            status = 1;
        } else {
            partial_out++;
        }
    }
    if (options.output_path && close(output) != 0) {
        cu_fail(options.output_path);
        status = 1;
    }
    if (options.input_path)
        close(input);
    print_records(&options, full_in, partial_in, full_out, partial_out);
    free(input_buffer);
    free(output_buffer);
    return status;
}
