#include "stdio.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include "string.h"

typedef struct
{
    char *str;
    size_t size;
    size_t written;
} FormatOutput;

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

static void format_string(FormatOutput *out, const char *s)
{
    while (*s)
        format_char(out, *s++);
}

static void itoa_internal(uint64_t n, char *buf, int *ti, int base, bool uppercase)
{
    const char *digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    if (n == 0) {
        buf[(*ti)++] = '0';
        return;
    }
    while (n > 0) {
        buf[(*ti)++] = digits[n % (uint64_t)base];
        n /= (uint64_t)base;
    }
}

int vsnprintf(char *str, size_t size, const char *format, va_list ap)
{
    FormatOutput out = {.str = str, .size = size, .written = 0};
    const char *f = format;
    while (*f) {
        if (*f != '%') {
            format_char(&out, *f++);
            continue;
        }
        f++;
        if (*f == '%') {
            format_char(&out, *f++);
            continue;
        }

        bool left_justify = false;
        if (*f == '-') {
            left_justify = true;
            f++;
        }
        char pad_char = ' ';
        if (*f == '0') {
            pad_char = '0';
            f++;
        }
        int width = 0;
        while (*f >= '0' && *f <= '9') {
            if (width < 1000000)
                width = width * 10 + (*f - '0');
            f++;
        }
        int length_mod = 0;
        while (*f == 'l') {
            length_mod++;
            f++;
        }

        if (*f == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            const int len = (int)strlen(s);
            if (!left_justify)
                format_repeat(&out, ' ', width > len ? width - len : 0);
            format_string(&out, s);
            if (left_justify)
                format_repeat(&out, ' ', width > len ? width - len : 0);
            f++;
            continue;
        }

        if (*f == 'd' || *f == 'i') {
            int64_t n;
            if (length_mod >= 2)
                n = va_arg(ap, int64_t);
            else if (length_mod == 1)
                n = va_arg(ap, long);
            else
                n = (int64_t)va_arg(ap, int);
            const bool negative = n < 0;
            const uint64_t un = negative ? (uint64_t)-(n + 1) + 1u : (uint64_t)n;
            char tmp[64];
            int ti = 0;
            itoa_internal(un, tmp, &ti, 10, false);
            const int content = ti + (negative ? 1 : 0);
            int padding = width > content ? width - content : 0;
            if (!left_justify && pad_char == ' ')
                format_repeat(&out, ' ', padding);
            if (negative)
                format_char(&out, '-');
            if (!left_justify && pad_char == '0')
                format_repeat(&out, '0', padding);
            while (ti > 0)
                format_char(&out, tmp[--ti]);
            if (left_justify)
                format_repeat(&out, ' ', padding);
            f++;
            continue;
        }

        if (*f == 'u' || *f == 'o' || *f == 'x' || *f == 'X') {
            uint64_t n;
            if (length_mod >= 2)
                n = va_arg(ap, uint64_t);
            else if (length_mod == 1)
                n = va_arg(ap, unsigned long);
            else
                n = (uint64_t)va_arg(ap, unsigned int);
            const int base = (*f == 'o') ? 8 : ((*f == 'x' || *f == 'X') ? 16 : 10);
            char tmp[64];
            int ti = 0;
            itoa_internal(n, tmp, &ti, base, *f == 'X');
            const int padding = width > ti ? width - ti : 0;
            if (!left_justify)
                format_repeat(&out, pad_char, padding);
            while (ti > 0)
                format_char(&out, tmp[--ti]);
            if (left_justify)
                format_repeat(&out, ' ', padding);
            f++;
            continue;
        }

        if (*f == 'p') {
            const uint64_t n = (uint64_t)va_arg(ap, void *);
            format_string(&out, "0x");
            char tmp[16];
            int ti = 0;
            itoa_internal(n, tmp, &ti, 16, false);
            while (ti < 16)
                tmp[ti++] = '0';
            while (ti > 0)
                format_char(&out, tmp[--ti]);
            f++;
            continue;
        }

        if (*f == 'c') {
            format_char(&out, (char)va_arg(ap, int));
            f++;
            continue;
        }
        format_char(&out, '%');
    }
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
