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
// not in the alphabet, or padding anywhere but at the end, is invalid.
static bool decode(int fd)
{
    uint8_t group[4];
    size_t used = 0;
    bool saw_end = false;
    bool ok = true;
    for (;;) {
        uint8_t c;
        const ssize_t got = read(fd, &c, 1);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (got == 0)
            break;
        if (c == '\n')
            continue;
        if (saw_end) {
            // Anything after a padded group is invalid, padding included.
            ok = false;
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
            bytes = group[3] == '=' ? 1 : 0; // a lone '=' there is not padding
        } else if (group[3] == '=') {
            bytes = 2;
        }
        if (bytes == 0 || a < 0 || b < 0 || c2 < 0 || d < 0) {
            ok = false;
            break;
        }
        const uint32_t value = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c2 << 6) | (uint32_t)d;
        uint8_t decoded[3] = {(uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value};
        if (cu_write_all(STDOUT_FILENO, decoded, (size_t)bytes) != CU_COPY_OK) {
            ok = false;
            break;
        }
        used = 0;
        if (bytes != 3)
            saw_end = true;
    }
    if (used != 0)
        ok = false; // an incomplete group is invalid input
    if (!ok)
        cu_error("invalid input");
    return ok;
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
        status = decode_input ? decode(STDIN_FILENO) : encode(STDIN_FILENO, wrap) ? 0 : 1;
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
