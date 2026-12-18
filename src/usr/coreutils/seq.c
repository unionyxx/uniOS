#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-w] [-s separator] [first [increment]] last";

// An operand: its value, and how it was written.
typedef struct
{
    double value;
    unsigned decimals; // digits after the decimal point
} Number;

static bool parse_number(const char *text, Number *number)
{
    if (!cu_parse_double(text, &number->value) || !__builtin_isfinite(number->value))
        return false;
    size_t decimals = 0;
    const char *dot = strchr(text, '.');
    if (dot) {
        for (dot++; *dot; dot++)
            decimals++;
    }
    // libc's fixed-point formatter supports at most 18 fractional digits.
    if (decimals > 18)
        return false;
    number->decimals = (unsigned)decimals;
    return true;
}

static bool format_supported(double value, unsigned decimals)
{
    if (decimals == 0 && value >= -0x1p63 && value < 0x1p63) {
        const int64_t integer = (int64_t)value;
        if ((double)integer == value)
            return true; // the exact integer path below does not use libc
    }
    long double scaled = (long double)value;
    if (scaled < 0.0L)
        scaled = -scaled;
    for (unsigned i = 0; i < decimals; i++)
        scaled *= 10.0L;
    return scaled <= 9.0e18L;
}

// Replaces `out` with `value` formatted to `decimals` places, or exactly when
// it is an integer that fits in 64 bits. The sizing pass prevents truncation.
static bool format(CuBuf *out, double value, unsigned decimals)
{
    out->size = 0;
    if (!__builtin_isfinite(value))
        return false;
    // The upper bound is exclusive: positive 2^63 is not an int64_t.
    if (decimals == 0 && value >= -0x1p63 && value < 0x1p63) {
        const int64_t integer = (int64_t)value;
        if ((double)integer == value) {
            cu_buf_put_i64(out, integer);
            return true;
        }
    }

    const char *pattern = decimals ? "%.*f" : "%.0f";
    const int length = snprintf(NULL, 0, pattern, (int)decimals, value);
    if (length < 0)
        return false;
    char local[64];
    char *text = (size_t)length < sizeof(local) ? local : cu_alloc((size_t)length + 1);
    const int written = snprintf(text, (size_t)length + 1, pattern, (int)decimals, value);
    if (written == length)
        cu_buf_put(out, text, (size_t)length);
    if (text != local)
        free(text);
    return written == length;
}

// Appends `text` zero-padded on the left to `width` characters in all,
// counting a leading sign.
static void put_padded(CuBuf *out, const CuBuf *text, size_t width)
{
    size_t offset = 0;
    if (text->size > 0 && (text->data[0] == '-' || text->data[0] == '+')) {
        cu_buf_putc(out, text->data[0]);
        offset = 1;
    }
    for (size_t padding = text->size < width ? width - text->size : 0; padding > 0; padding--)
        cu_buf_putc(out, '0');
    cu_buf_put(out, text->data + offset, text->size - offset);
}

COREUTIL_COMMAND(seq)
{
    bool pad = false;
    const char *separator = "\n";
    int option;
    while ((option = cu_getopt(argc, argv, "ws:", synopsis)) != -1) {
        if (option == 'w')
            pad = true;
        else
            separator = optarg;
    }

    const int operands = argc - optind;
    if (operands < 1 || operands > 3)
        cu_usage(synopsis);
    Number parsed[3];
    for (int i = 0; i < operands; i++) {
        if (!parse_number(argv[optind + i], &parsed[i]))
            cu_bad_number("operand", argv[optind + i]);
    }
    const Number first = operands == 1 ? (Number){1.0, 0} : parsed[0];
    const Number increment = operands == 3 ? parsed[1] : (Number){1.0, 0};
    const Number last = parsed[operands - 1];
    if (increment.value == 0.0) {
        cu_error("increment cannot be zero");
        return 1;
    }

    unsigned decimals = first.decimals;
    if (increment.decimals > decimals)
        decimals = increment.decimals;
    if (last.decimals > decimals)
        decimals = last.decimals;
    for (int i = 0; i < operands; i++) {
        if (!format_supported(parsed[i].value, decimals))
            cu_bad_number("operand", argv[optind + i]);
    }

    // The number of terms. The tolerance lets "0 0.1 0.3" reach its last term
    // although the division lands just below an integer in binary floating
    // point. A step that points away from the last term prints nothing. Long
    // double intermediates avoid overflowing on a finite, cancellable range.
    const long double span = ((long double)last.value - (long double)first.value) / (long double)increment.value;
    uint64_t count = 0;
    if (span >= 0.0) {
        const long double eased = span + 1e-9L;
        if (!__builtin_isfinite(eased) || eased >= (long double)UINT64_MAX) {
            cu_error("sequence is too long");
            return 2;
        }
        // Truncation is floor here, as the value is not negative. The bound
        // above also leaves room for the final + 1.
        count = (uint64_t)eased + 1;
    }

    // Every term is first + i * increment: multiplying instead of adding
    // keeps the terms from drifting away from the operands' precision.
    CuBuf text = {NULL, 0, 0};
    size_t width = 0;
    if (pad) {
        // The widest term is always one of the two ends.
        const long double end =
            count > 0 ? (long double)first.value + (long double)(count - 1) * (long double)increment.value : 0.0L;
        const double ends[2] = {first.value, (double)end};
        for (int i = 0; i < 2 && (i == 0 || count > 0); i++) {
            if (!format(&text, ends[i], decimals)) {
                cu_error("number formatting failed");
                free(text.data);
                return 1;
            }
            if (text.size > width)
                width = text.size;
        }
    }

    bool ok = true;
    CuBuf out = {NULL, 0, 0};
    for (uint64_t i = 0; i < count; i++) {
        if (i > 0)
            cu_buf_puts(&out, separator);
        const long double term = (long double)first.value + (long double)i * (long double)increment.value;
        if (!format(&text, (double)term, decimals)) {
            cu_error("number formatting failed");
            ok = false;
            break;
        }
        if (pad)
            put_padded(&out, &text, width);
        else
            cu_buf_put(&out, text.data, text.size);
    }
    if (ok && count > 0)
        cu_buf_putc(&out, '\n');
    if (ok && cu_write_all(STDOUT_FILENO, out.data, out.size) != CU_COPY_OK) {
        cu_fail("stdout");
        ok = false;
    }
    free(text.data);
    free(out.data);
    return ok ? 0 : 1;
}
