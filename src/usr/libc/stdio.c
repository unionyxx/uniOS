#include "stdio.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "stdlib.h"

typedef struct
{
    char *str;
    size_t size;
    size_t written;
} FormatOutput;

enum
{
    FORMAT_LEFT = 1u << 0,
    FORMAT_PLUS = 1u << 1,
    FORMAT_SPACE = 1u << 2,
    FORMAT_ALT = 1u << 3,
    FORMAT_ZERO = 1u << 4,
};

typedef enum
{
    LENGTH_DEFAULT,
    LENGTH_HH,
    LENGTH_H,
    LENGTH_L,
    LENGTH_LL,
    LENGTH_J,
    LENGTH_Z,
    LENGTH_T,
    LENGTH_LONG_DOUBLE,
} FormatLength;

static void format_char(FormatOutput *out, char c)
{
    if (out->size != 0 && out->written < out->size - 1)
        out->str[out->written] = c;
    out->written++;
}

static void format_repeat(FormatOutput *out, char c, int count)
{
    while (count-- > 0)
        format_char(out, c);
}

static void format_data(FormatOutput *out, const char *data, size_t length)
{
    for (size_t i = 0; i < length; i++)
        format_char(out, data[i]);
}

static void format_padded(FormatOutput *out, const char *data, size_t length, unsigned int flags, int width,
                          int precision)
{
    if (precision >= 0 && (size_t)precision < length)
        length = (size_t)precision;
    const int padding = width > (int)length ? width - (int)length : 0;
    if ((flags & FORMAT_LEFT) == 0)
        format_repeat(out, ' ', padding);
    format_data(out, data, length);
    if ((flags & FORMAT_LEFT) != 0)
        format_repeat(out, ' ', padding);
}

static void format_number(FormatOutput *out, char sign, const char *prefix, size_t prefix_length, const char *body,
                          size_t body_length, unsigned int flags, int width)
{
    const int content = (sign != 0 ? 1 : 0) + (int)prefix_length + (int)body_length;
    const int padding = width > content ? width - content : 0;
    if ((flags & (FORMAT_LEFT | FORMAT_ZERO)) == 0)
        format_repeat(out, ' ', padding);
    if (sign)
        format_char(out, sign);
    format_data(out, prefix, prefix_length);
    if ((flags & (FORMAT_LEFT | FORMAT_ZERO)) == FORMAT_ZERO)
        format_repeat(out, '0', padding);
    format_data(out, body, body_length);
    if ((flags & FORMAT_LEFT) != 0)
        format_repeat(out, ' ', padding);
}

static size_t unsigned_digits(uint64_t value, unsigned int base, bool uppercase, char *reversed)
{
    static const char lowercase[] = "0123456789abcdef";
    static const char upper[] = "0123456789ABCDEF";
    const char *digits = uppercase ? upper : lowercase;
    size_t length = 0;
    do {
        reversed[length++] = digits[value % base];
        value /= base;
    } while (value);
    return length;
}

static intmax_t signed_argument(va_list *ap, FormatLength length)
{
    switch (length) {
        case LENGTH_HH:
            return (signed char)va_arg(*ap, int);
        case LENGTH_H:
            return (short)va_arg(*ap, int);
        case LENGTH_L:
            return va_arg(*ap, long);
        case LENGTH_LL:
            return va_arg(*ap, long long);
        case LENGTH_J:
            return va_arg(*ap, intmax_t);
        case LENGTH_Z:
        case LENGTH_T:
            return va_arg(*ap, ptrdiff_t);
        default:
            return va_arg(*ap, int);
    }
}

static uintmax_t unsigned_argument(va_list *ap, FormatLength length)
{
    switch (length) {
        case LENGTH_HH:
            return (unsigned char)va_arg(*ap, unsigned int);
        case LENGTH_H:
            return (unsigned short)va_arg(*ap, unsigned int);
        case LENGTH_L:
            return va_arg(*ap, unsigned long);
        case LENGTH_LL:
            return va_arg(*ap, unsigned long long);
        case LENGTH_J:
            return va_arg(*ap, uintmax_t);
        case LENGTH_Z:
            return va_arg(*ap, size_t);
        case LENGTH_T:
            return (uintmax_t)va_arg(*ap, ptrdiff_t);
        default:
            return va_arg(*ap, unsigned int);
    }
}

static long double float_argument(va_list *ap, FormatLength length)
{
    return length == LENGTH_LONG_DOUBLE ? va_arg(*ap, long double) : (long double)va_arg(*ap, double);
}

static const uint64_t k_pow10[] = {
    1ULL,
    10ULL,
    100ULL,
    1000ULL,
    10000ULL,
    100000ULL,
    1000000ULL,
    10000000ULL,
    100000000ULL,
    1000000000ULL,
    10000000000ULL,
    100000000000ULL,
    1000000000000ULL,
    10000000000000ULL,
    100000000000000ULL,
    1000000000000000ULL,
    10000000000000000ULL,
    100000000000000000ULL,
    1000000000000000000ULL,
};

static size_t format_fixed(long double value, int precision, bool trim, char *body)
{
    const long double scaled = value * (long double)k_pow10[precision];
    if (scaled > 9000000000000000000.0L)
        return 0;
    const uint64_t rounded = (uint64_t)(scaled + 0.5L);
    const uint64_t scale = k_pow10[precision];
    const uint64_t integer = rounded / scale;
    uint64_t fraction = rounded % scale;
    char reversed[32];
    const size_t integer_digits = unsigned_digits(integer, 10, false, reversed);
    size_t length = 0;
    for (size_t i = integer_digits; i > 0; i--)
        body[length++] = reversed[i - 1];

    int fractional_digits = precision;
    if (trim) {
        while (fractional_digits > 0 && fraction % 10 == 0) {
            fraction /= 10;
            fractional_digits--;
        }
    }
    if (fractional_digits > 0) {
        body[length++] = '.';
        for (int position = fractional_digits - 1; position >= 0; position--) {
            const uint64_t divisor = k_pow10[position];
            body[length++] = (char)('0' + (fraction / divisor) % 10);
        }
    }
    return length;
}

static long double normalized_float(long double value, int *exponent)
{
    *exponent = 0;
    if (value == 0.0L)
        return value;
    while (value >= 10.0L) {
        value /= 10.0L;
        (*exponent)++;
    }
    while (value < 1.0L) {
        value *= 10.0L;
        (*exponent)--;
    }
    return value;
}

static size_t format_scientific(long double value, int exponent, int precision, bool uppercase, bool trim, char *body)
{
    const uint64_t scale = k_pow10[precision];
    uint64_t rounded = (uint64_t)(value * (long double)scale + 0.5L);
    if (rounded >= 10ULL * scale) {
        rounded = (rounded + 5ULL) / 10ULL;
        exponent++;
    }
    body[0] = (char)('0' + rounded / scale);
    size_t length = 1;
    uint64_t fraction = rounded % scale;
    int fractional_digits = precision;
    if (trim) {
        while (fractional_digits > 0 && fraction % 10 == 0) {
            fraction /= 10;
            fractional_digits--;
        }
    }
    if (fractional_digits > 0) {
        body[length++] = '.';
        for (int position = fractional_digits - 1; position >= 0; position--) {
            const uint64_t divisor = k_pow10[position];
            body[length++] = (char)('0' + (fraction / divisor) % 10);
        }
    }
    body[length++] = uppercase ? 'E' : 'e';
    body[length++] = exponent < 0 ? '-' : '+';
    const unsigned int absolute_exponent = exponent < 0 ? (unsigned int)-exponent : (unsigned int)exponent;
    char reversed[16];
    const size_t exponent_digits = unsigned_digits(absolute_exponent, 10, false, reversed);
    if (exponent_digits < 2)
        body[length++] = '0';
    for (size_t i = exponent_digits; i > 0; i--)
        body[length++] = reversed[i - 1];
    return length;
}

static int format_float(FormatOutput *out, char specifier, long double input, unsigned int flags, int width,
                        int precision)
{
    const bool uppercase = isupper((unsigned char)specifier) != 0;
    char sign = 0;
    char body[96];
    size_t body_length;
    if (input != input) {
        memcpy(body, uppercase ? "NAN" : "nan", 3);
        body_length = 3;
        flags &= ~FORMAT_ZERO;
    } else if (input == __builtin_inf() || input == -__builtin_inf()) {
        if (__builtin_signbit(input))
            sign = '-';
        else if ((flags & FORMAT_PLUS) != 0)
            sign = '+';
        else if ((flags & FORMAT_SPACE) != 0)
            sign = ' ';
        memcpy(body, uppercase ? "INF" : "inf", 3);
        body_length = 3;
        flags &= ~FORMAT_ZERO;
    } else {
        if (__builtin_signbit(input))
            sign = '-';
        else if ((flags & FORMAT_PLUS) != 0)
            sign = '+';
        else if ((flags & FORMAT_SPACE) != 0)
            sign = ' ';
        if (sign == '-')
            input = -input;
        if (precision < 0)
            precision = 6;
        if (precision > 18) {
            errno = EOVERFLOW;
            return -1;
        }

        const int lower = tolower((unsigned char)specifier);
        int exponent = 0;
        const long double normalized = normalized_float(input, &exponent);
        const bool trim = lower == 'g' && (flags & FORMAT_ALT) == 0;
        if (lower == 'g' && precision == 0)
            precision = 1;

        if (lower == 'f' || (lower == 'g' && exponent >= -4 && exponent < precision)) {
            if (lower == 'g')
                precision = precision - exponent - 1;
            if (precision > 18) {
                errno = EOVERFLOW;
                return -1;
            }
            body_length = format_fixed(input, precision, trim, body);
            if (body_length == 0 && input != 0.0L) {
                errno = EOVERFLOW;
                return -1;
            }
            if (precision == 0 && (flags & FORMAT_ALT) != 0) {
                size_t integer_length = body_length;
                body[integer_length++] = '.';
                body_length = integer_length;
            }
        } else {
            if (lower == 'g')
                precision--;
            body_length = format_scientific(normalized, exponent, precision, uppercase, trim, body);
            if (precision == 0 && (flags & FORMAT_ALT) != 0) {
                size_t exponent_at = 1;
                while (exponent_at < body_length && body[exponent_at] != 'e' && body[exponent_at] != 'E')
                    exponent_at++;
                for (size_t i = body_length; i > exponent_at; i--)
                    body[i] = body[i - 1];
                body[exponent_at] = '.';
                body_length++;
            }
        }
    }
    format_number(out, sign, "", 0, body, body_length, flags, width);
    return 0;
}

static int format_integer(FormatOutput *out, char specifier, uintmax_t value, bool negative, unsigned int flags,
                          int width, int precision, bool uppercase)
{
    unsigned int base = 10;
    const char *prefix = "";
    size_t prefix_length = 0;
    if (specifier == 'o') {
        base = 8;
    } else if (specifier == 'x' || specifier == 'X' || specifier == 'p') {
        base = 16;
        if (specifier == 'p' || ((flags & FORMAT_ALT) != 0 && value != 0)) {
            prefix = specifier == 'X' ? "0X" : "0x";
            prefix_length = 2;
        }
    }

    char sign = 0;
    if (negative)
        sign = '-';
    else if ((flags & FORMAT_PLUS) != 0 && (specifier == 'd' || specifier == 'i'))
        sign = '+';
    else if ((flags & FORMAT_SPACE) != 0 && (specifier == 'd' || specifier == 'i'))
        sign = ' ';

    char reversed[64];
    size_t digit_count = 0;
    if (!(value == 0 && precision == 0)) {
        if (value == 0)
            reversed[digit_count++] = '0';
        else
            digit_count = unsigned_digits(value, base, uppercase, reversed);
    }
    if (specifier == 'o' && (flags & FORMAT_ALT) != 0 && precision <= (int)digit_count)
        precision = (int)digit_count + 1;

    char body[96];
    size_t body_length = 0;
    const int leading_zeroes = precision > (int)digit_count ? precision - (int)digit_count : 0;
    while ((int)body_length < leading_zeroes)
        body[body_length++] = '0';
    while (digit_count > 0)
        body[body_length++] = reversed[--digit_count];
    if (precision >= 0)
        flags &= ~FORMAT_ZERO;
    format_number(out, sign, prefix, prefix_length, body, body_length, flags, width);
    return 0;
}

static int format_fail(FormatOutput *out, int error)
{
    if (out->size != 0)
        out->str[out->written < out->size - 1 ? out->written : out->size - 1] = '\0';
    errno = error;
    return -1;
}

int vsnprintf(char *str, size_t size, const char *format, va_list ap)
{
    FormatOutput out = {.str = str, .size = size, .written = 0};
    va_list args;
    va_copy(args, ap);
    const char *cursor = format;
    while (*cursor) {
        if (*cursor != '%') {
            format_char(&out, *cursor++);
            continue;
        }
        cursor++;
        if (*cursor == '%') {
            format_char(&out, *cursor++);
            continue;
        }

        unsigned int flags = 0;
        for (;;) {
            if (*cursor == '-')
                flags |= FORMAT_LEFT;
            else if (*cursor == '+')
                flags |= FORMAT_PLUS;
            else if (*cursor == ' ')
                flags |= FORMAT_SPACE;
            else if (*cursor == '#')
                flags |= FORMAT_ALT;
            else if (*cursor == '0')
                flags |= FORMAT_ZERO;
            else
                break;
            cursor++;
        }

        int width = 0;
        if (*cursor == '*') {
            width = va_arg(args, int);
            cursor++;
            if (width < 0) {
                flags |= FORMAT_LEFT;
                width = width == INT_MIN ? INT_MAX : -width;
            }
        } else {
            while (isdigit((unsigned char)*cursor)) {
                if (width > (INT_MAX - 9) / 10) {
                    va_end(args);
                    return format_fail(&out, EOVERFLOW);
                }
                width = width * 10 + (*cursor++ - '0');
            }
        }

        int precision = -1;
        if (*cursor == '.') {
            cursor++;
            precision = 0;
            if (*cursor == '*') {
                precision = va_arg(args, int);
                cursor++;
                if (precision < 0)
                    precision = -1;
            } else {
                while (isdigit((unsigned char)*cursor)) {
                    if (precision > (INT_MAX - 9) / 10) {
                        va_end(args);
                        return format_fail(&out, EOVERFLOW);
                    }
                    precision = precision * 10 + (*cursor++ - '0');
                }
            }
        }

        FormatLength length = LENGTH_DEFAULT;
        if (*cursor == 'h') {
            cursor++;
            length = LENGTH_H;
            if (*cursor == 'h') {
                cursor++;
                length = LENGTH_HH;
            }
        } else if (*cursor == 'l') {
            cursor++;
            length = LENGTH_L;
            if (*cursor == 'l') {
                cursor++;
                length = LENGTH_LL;
            }
        } else if (*cursor == 'j') {
            cursor++;
            length = LENGTH_J;
        } else if (*cursor == 'z') {
            cursor++;
            length = LENGTH_Z;
        } else if (*cursor == 't') {
            cursor++;
            length = LENGTH_T;
        } else if (*cursor == 'L') {
            cursor++;
            length = LENGTH_LONG_DOUBLE;
        }

        const char specifier = *cursor++;
        if (!specifier) {
            va_end(args);
            return format_fail(&out, EINVAL);
        }
        if (specifier == 's') {
            if (length != LENGTH_DEFAULT && length != LENGTH_L) {
                va_end(args);
                return format_fail(&out, EINVAL);
            }
            if (length == LENGTH_L) {
                va_end(args);
                return format_fail(&out, ENOTSUP);
            }
            const char *text = va_arg(args, const char *);
            if (!text)
                text = "(null)";
            const size_t text_length = precision >= 0 ? strnlen(text, (size_t)precision) : strlen(text);
            format_padded(&out, text, text_length, flags, width, precision);
            continue;
        }
        if (specifier == 'c') {
            const char character = (char)va_arg(args, int);
            format_padded(&out, &character, 1, flags, width, -1);
            continue;
        }
        if (specifier == 'd' || specifier == 'i') {
            const intmax_t signed_value = signed_argument(&args, length);
            const bool negative = signed_value < 0;
            const uintmax_t value = negative ? (uintmax_t)(-(signed_value + 1)) + 1 : (uintmax_t)signed_value;
            format_integer(&out, specifier, value, negative, flags, width, precision, false);
            continue;
        }
        if (specifier == 'u' || specifier == 'o' || specifier == 'x' || specifier == 'X') {
            format_integer(&out, specifier, unsigned_argument(&args, length), false, flags, width, precision,
                           specifier == 'X');
            continue;
        }
        if (specifier == 'p') {
            format_integer(&out, specifier, (uintptr_t)va_arg(args, void *), false, flags | FORMAT_ALT, width,
                           precision, false);
            continue;
        }
        if (specifier == 'n') {
            void *destination = va_arg(args, void *);
            if (!destination) {
                va_end(args);
                return format_fail(&out, EINVAL);
            }
            switch (length) {
                case LENGTH_HH:
                    *(signed char *)destination = (signed char)out.written;
                    break;
                case LENGTH_H:
                    *(short *)destination = (short)out.written;
                    break;
                case LENGTH_DEFAULT:
                    *(int *)destination = (int)out.written;
                    break;
                case LENGTH_L:
                    *(long *)destination = (long)out.written;
                    break;
                case LENGTH_LL:
                    *(long long *)destination = (long long)out.written;
                    break;
                case LENGTH_J:
                    *(intmax_t *)destination = (intmax_t)out.written;
                    break;
                case LENGTH_Z:
                    *(size_t *)destination = out.written;
                    break;
                case LENGTH_T:
                    *(ptrdiff_t *)destination = (ptrdiff_t)out.written;
                    break;
                default:
                    va_end(args);
                    return format_fail(&out, EINVAL);
            }
            continue;
        }
        if (specifier == 'f' || specifier == 'F' || specifier == 'e' || specifier == 'E' || specifier == 'g' ||
            specifier == 'G') {
            if (format_float(&out, specifier, float_argument(&args, length), flags, width, precision) != 0) {
                va_end(args);
                return format_fail(&out, errno);
            }
            continue;
        }
        va_end(args);
        return format_fail(&out, specifier == 'a' || specifier == 'A' ? ENOTSUP : EINVAL);
    }
    va_end(args);
    if (size != 0)
        str[out.written < size - 1 ? out.written : size - 1] = '\0';
    if (out.written > INT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return (int)out.written;
}

int vsprintf(char *str, const char *format, va_list ap)
{
    return vsnprintf(str, 0x7FFFFFFF, format, ap);
}

int snprintf(char *str, size_t size, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    const int ret = vsnprintf(str, size, format, ap);
    va_end(ap);
    return ret;
}

int sprintf(char *str, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    const int ret = vsprintf(str, format, ap);
    va_end(ap);
    return ret;
}

int printf(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    const int ret = vfprintf(stdout, format, ap);
    va_end(ap);
    return ret;
}
