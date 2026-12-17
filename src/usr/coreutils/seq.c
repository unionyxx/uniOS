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
    if (!cu_parse_double(text, &number->value))
        return false;
    number->decimals = 0;
    for (const char *dot = strchr(text, '.'); dot && *++dot;)
        number->decimals++;
    return true;
}

// Writes `value` with `decimals` places, or exactly when it is an integer
// that fits in 64 bits. Returns the number of characters written.
static int format(char *out, size_t capacity, double value, unsigned decimals)
{
    // Outside this range the conversion to int64_t is not defined.
    const bool fits = value >= -9.0e18 && value <= 9.0e18;
    if (decimals == 0 && fits) {
        const int64_t integer = (int64_t)value;
        if ((double)integer == value) {
            CuBuf digits = {NULL, 0, 0};
            cu_buf_put_i64(&digits, integer);
            const int length = digits.size < capacity ? (int)digits.size : 0;
            memcpy(out, digits.data, (size_t)length);
            out[length] = '\0';
            free(digits.data);
            return length;
        }
    }
    return snprintf(out, capacity, decimals ? "%.*f" : "%.0f", (int)decimals, value);
}

// Appends `text` zero-padded on the left to `width` characters in all,
// counting a leading sign.
static void put_padded(CuBuf *out, const char *text, size_t width)
{
    const size_t length = strlen(text);
    if (*text == '-' || *text == '+')
        cu_buf_putc(out, *text++);
    for (size_t padding = length < width ? width - length : 0; padding > 0; padding--)
        cu_buf_putc(out, '0');
    cu_buf_puts(out, text);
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

    // The number of terms. The tolerance lets "0 0.1 0.3" reach its last term
    // although the division lands just below an integer in binary floating
    // point. A step that points away from the last term prints nothing.
    const double span = (last.value - first.value) / increment.value;
    uint64_t count = 0;
    if (span >= 0.0) {
        const double eased = span + 1e-9;
        // Truncation is floor here, as the value is not negative.
        count = eased >= 1e15 ? UINT64_MAX : (uint64_t)eased + 1;
    }

    unsigned decimals = first.decimals;
    if (increment.decimals > decimals)
        decimals = increment.decimals;
    if (last.decimals > decimals)
        decimals = last.decimals;

    // Every term is first + i * increment: multiplying instead of adding
    // keeps the terms from drifting away from the operands' precision.
    char text[64];
    size_t width = 0;
    if (pad) {
        // The widest term is always one of the two ends.
        const double ends[2] = {first.value, count > 0 ? first.value + (double)(count - 1) * increment.value : 0.0};
        for (int i = 0; i < 2 && (i == 0 || count > 0); i++) {
            const int length = format(text, sizeof(text), ends[i], decimals);
            if (length > 0 && (size_t)length > width)
                width = (size_t)length;
        }
    }

    CuBuf out = {NULL, 0, 0};
    for (uint64_t i = 0; i < count; i++) {
        if (i > 0)
            cu_buf_puts(&out, separator);
        format(text, sizeof(text), first.value + (double)i * increment.value, decimals);
        if (pad)
            put_padded(&out, text, width);
        else
            cu_buf_puts(&out, text);
    }
    if (count > 0)
        cu_buf_putc(&out, '\n');
    const bool ok = cu_write_all(STDOUT_FILENO, out.data, out.size) == CU_COPY_OK;
    free(out.data);
    if (!ok)
        cu_fail("stdout");
    return ok ? 0 : 1;
}
