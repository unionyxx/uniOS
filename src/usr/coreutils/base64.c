#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-d] [-D] [-w count] [file ...]";

static const char k_alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int decode_char(uint8_t c)
{
    // strchr would otherwise report NUL as the alphabet's terminator.
    if (c == 0)
        return -1;
    const char *found = strchr(k_alphabet, c);
    return found ? (int)(found - k_alphabet) : -1;
}

// Encodes one final or complete group of at most three bytes.
static void encode_group(CuBuf *out, const uint8_t *data, size_t size)
{
    for (size_t i = 0; i < size; i += 3) {
        const size_t left = size - i;
        const uint32_t value = ((uint32_t)data[i] << 16) | ((left > 1 ? (uint32_t)data[i + 1] : 0u) << 8) |
                               (left > 2 ? (uint32_t)data[i + 2] : 0u);
        cu_buf_putc(out, k_alphabet[(value >> 18) & 63]);
        cu_buf_putc(out, k_alphabet[(value >> 12) & 63]);
        cu_buf_putc(out, left > 1 ? k_alphabet[(value >> 6) & 63] : '=');
        cu_buf_putc(out, left > 2 ? k_alphabet[value & 63] : '=');
    }
}

static void emit_encoded(CuBuf *out, const uint8_t *data, size_t size, size_t wrap, size_t *column)
{
    char encoded[4];
    CuBuf group = {(uint8_t *)encoded, 0, sizeof(encoded)};
    encode_group(&group, data, size);
    for (size_t i = 0; i < group.size; i++) {
        cu_buf_putc(out, encoded[i]);
        (*column)++;
        if (wrap != 0 && *column == wrap) {
            cu_buf_putc(out, '\n');
            *column = 0;
        }
    }
}

// Encodes in lines of exactly `wrap` characters (except the last). A zero
// width disables both wrapping and the final newline.
static bool encode(int fd, size_t wrap)
{
    uint8_t *input = cu_alloc(CU_IO_BYTES + 2);
    CuBuf out = {NULL, 0, 0};
    size_t carry = 0;
    size_t column = 0;
    bool ok = true;
    for (;;) {
        const ssize_t got = read(fd, input + carry, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            cu_fail("input");
            ok = false;
            break;
        }
        if (got == 0)
            break;
        const size_t total = carry + (size_t)got;
        const size_t whole = total / 3 * 3;
        for (size_t i = 0; i < whole; i += 3)
            emit_encoded(&out, input + i, 3, wrap, &column);
        carry = total - whole;
        memmove(input, input + whole, carry);
        if (cu_write_all(STDOUT_FILENO, out.data, out.size) != CU_COPY_OK) {
            cu_fail("stdout");
            ok = false;
            break;
        }
        out.size = 0;
    }
    if (ok) {
        if (carry != 0)
            emit_encoded(&out, input, carry, wrap, &column);
        if (wrap != 0 && column != 0)
            cu_buf_putc(&out, '\n');
        if (cu_write_all(STDOUT_FILENO, out.data, out.size) != CU_COPY_OK) {
            cu_fail("stdout");
            ok = false;
        }
    }
    free(input);
    free(out.data);
    return ok;
}

// Decodes groups of four characters, ignoring newlines. Anything else that is
// not in the alphabet, noncanonical trailing bits, or padding anywhere but at
// the end is invalid. Input and output both move in chunks.
static bool decode(int fd)
{
    enum
    {
        DECODE_INVALID = 1,
        DECODE_READ_FAILED,
        DECODE_WRITE_FAILED
    };
    uint8_t *input = cu_alloc(CU_IO_BYTES);
    CuBuf out = {NULL, 0, 0};
    uint8_t group[4];
    size_t used = 0;
    bool saw_end = false;
    int failure = 0;
    for (;;) {
        const ssize_t got = read(fd, input, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            failure = DECODE_READ_FAILED;
            break;
        }
        if (got == 0)
            break;
        for (ssize_t i = 0; i < got; i++) {
            const uint8_t c = input[i];
            if (c == '\n')
                continue;
            if (saw_end) {
                // Anything after a padded group is invalid, padding included.
                failure = DECODE_INVALID;
                break;
            }
            group[used++] = c;
            if (used < 4)
                continue;

            const int a = decode_char(group[0]);
            const int b = decode_char(group[1]);
            const int c2 = group[2] == '=' ? 0 : decode_char(group[2]);
            const int d = group[3] == '=' ? 0 : decode_char(group[3]);
            int bytes = 3;
            if (group[2] == '=') {
                // One decoded byte uses all but the low four bits of b.
                bytes = group[3] == '=' && (b & 15) == 0 ? 1 : 0;
            } else if (group[3] == '=') {
                // Two decoded bytes use all but the low two bits of c2.
                bytes = (c2 & 3) == 0 ? 2 : 0;
            }
            if (bytes == 0 || a < 0 || b < 0 || c2 < 0 || d < 0) {
                failure = DECODE_INVALID;
                break;
            }
            const uint32_t value = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c2 << 6) | (uint32_t)d;
            const uint8_t decoded[3] = {(uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value};
            cu_buf_put(&out, decoded, (size_t)bytes);
            used = 0;
            if (bytes != 3)
                saw_end = true;
        }
        // Preserve a valid prefix when invalid input follows it, and never
        // confuse an output failure with malformed base64.
        if (out.size > 0) {
            if (cu_write_all(STDOUT_FILENO, out.data, out.size) != CU_COPY_OK) {
                failure = DECODE_WRITE_FAILED;
                break;
            }
            out.size = 0;
        }
        if (failure != 0)
            break;
    }
    if (failure == 0 && used != 0)
        failure = DECODE_INVALID; // an incomplete group is invalid input

    const int saved = errno;
    free(input);
    free(out.data);
    errno = saved;
    if (failure == DECODE_READ_FAILED)
        cu_fail("input");
    else if (failure == DECODE_WRITE_FAILED)
        cu_fail("stdout");
    else if (failure == DECODE_INVALID)
        cu_error("invalid input");
    return failure == 0;
}

COREUTIL_COMMAND(base64)
{
    bool decode_input = false;
    size_t wrap = 76;
    int option;
    while ((option = cu_getopt(argc, argv, "dDw:", synopsis)) != -1) {
        if (option == 'd' || option == 'D')
            decode_input = true;
        else {
            uint64_t value;
            if (!cu_parse_u64(optarg, &value) || value > SIZE_MAX)
                cu_bad_number("wrap count", optarg);
            wrap = (size_t)value;
        }
    }

    const int count = argc - optind;
    int status = 0;
    if (count == 0) {
        const bool ok = decode_input ? decode(STDIN_FILENO) : encode(STDIN_FILENO, wrap);
        status = ok ? 0 : 1;
    }
    for (int i = optind; i < argc; i++) {
        const bool standard_input = strcmp(argv[i], "-") == 0;
        const int fd = standard_input ? STDIN_FILENO : open(argv[i], O_RDONLY);
        if (fd < 0) {
            cu_fail(argv[i]);
            status = 1;
            continue;
        }
        const bool ok = decode_input ? decode(fd) : encode(fd, wrap);
        if (!ok)
            status = 1;
        if (!standard_input)
            close(fd);
    }
    return status;
}
