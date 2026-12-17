#include "string.h"

#include <emmintrin.h>
#include <errno.h>

#include "stdio.h"
#include "stdlib.h"

size_t strlen(const char *s)
{
    size_t len = 0;
    while (*s++)
        len++;
    return len;
}

size_t strnlen(const char *s, size_t maxlen)
{
    size_t len = 0;
    while (len < maxlen && s[len])
        len++;
    return len;
}

char *strcpy(char *dest, const char *src)
{
    char *d = dest;
    while ((*d++ = *src++))
        ;
    return dest;
}

char *strcat(char *dest, const char *src)
{
    char *d = dest;
    while (*d)
        d++;
    while ((*d++ = *src++))
        ;
    return dest;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    char *ret = dst;
    while (n && (*dst++ = *src++))
        n--;
    while (n--)
        *dst++ = '\0';
    return ret;
}

char *stpncpy(char *dst, const char *src, size_t n)
{
    while (n && *src) {
        *dst++ = *src++;
        n--;
    }
    char *end = dst;
    while (n--)
        *dst++ = '\0';
    return end;
}

char *strncat(char *dst, const char *src, size_t n)
{
    char *ret = dst;
    while (*dst)
        dst++;
    while (n && (*dst++ = *src++))
        n--;
    if (n == 0)
        *dst = '\0';
    return ret;
}

int strcmp(const char *s1, const char *s2)
{
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

int strncmp(const char *s1, const char *s2, size_t n)
{
    if (n == 0)
        return 0;
    while (n-- > 1 && *s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

char *strchr(const char *s, int c)
{
    while (*s != (char)c) {
        if (!*s++)
            return NULL;
    }
    return (char *)s;
}

char *strrchr(const char *s, int c)
{
    char *last = NULL;
    do {
        if (*s == (char)c)
            last = (char *)s;
    } while (*s++);
    return last;
}

char *strstr(const char *haystack, const char *needle)
{
    if (!*needle)
        return (char *)haystack;
    for (; *haystack; haystack++) {
        if (*haystack != *needle)
            continue;
        const char *h = haystack, *n = needle;
        while (*h && *n && *h == *n) {
            h++;
            n++;
        }
        if (!*n)
            return (char *)haystack;
    }
    return (char *)0;
}

size_t strlcpy(char *dst, const char *src, size_t dst_size)
{
    // BSD-style bounded copy: always NUL-terminates when dst_size > 0 and
    // returns strlen(src). A NULL src copies an empty string (the defensive
    // behavior of the per-app copy helpers this replaces).
    if (!src)
        src = "";
    const size_t src_len = strlen(src);
    if (dst && dst_size > 0) {
        const size_t n = src_len < dst_size - 1 ? src_len : dst_size - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return src_len;
}

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

int strcasecmp(const char *s1, const char *s2)
{
    return strncasecmp(s1, s2, SIZE_MAX);
}

int strncasecmp(const char *s1, const char *s2, size_t n)
{
    while (n && *s1 && ascii_lower(*s1) == ascii_lower(*s2)) {
        s1++;
        s2++;
        n--;
    }
    if (n == 0)
        return 0;
    return (int)(unsigned char)ascii_lower(*s1) - (int)(unsigned char)ascii_lower(*s2);
}

char *strcasestr(const char *haystack, const char *needle)
{
    if (!*needle)
        return (char *)haystack;
    for (; *haystack; haystack++) {
        const char *h = haystack, *n = needle;
        while (*h && *n && ascii_lower(*h) == ascii_lower(*n)) {
            h++;
            n++;
        }
        if (!*n)
            return (char *)haystack;
    }
    return NULL;
}

void *memchr(const void *s, int c, size_t n)
{
    const uint8_t *p = (const uint8_t *)s;
    while (n--) {
        if (*p == (uint8_t)c)
            return (void *)p;
        p++;
    }
    return NULL;
}

void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = (uint8_t *)dst;

    while (n && ((uintptr_t)d & 15)) {
        *d++ = (uint8_t)c;
        n--;
    }

    if (n >= 16) {
        __m128i v = _mm_set1_epi8((char)c);
        while (n >= 64) {
            _mm_store_si128((__m128i *)(d + 0), v);
            _mm_store_si128((__m128i *)(d + 16), v);
            _mm_store_si128((__m128i *)(d + 32), v);
            _mm_store_si128((__m128i *)(d + 48), v);
            d += 64;
            n -= 64;
        }
        while (n >= 16) {
            _mm_store_si128((__m128i *)d, v);
            d += 16;
            n -= 16;
        }
    }

    while (n--)
        *d++ = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (n && ((uintptr_t)d & 15)) {
        *d++ = *s++;
        n--;
    }

    while (n >= 64) {
        _mm_store_si128((__m128i *)(d + 0), _mm_loadu_si128((const __m128i *)(s + 0)));
        _mm_store_si128((__m128i *)(d + 16), _mm_loadu_si128((const __m128i *)(s + 16)));
        _mm_store_si128((__m128i *)(d + 32), _mm_loadu_si128((const __m128i *)(s + 32)));
        _mm_store_si128((__m128i *)(d + 48), _mm_loadu_si128((const __m128i *)(s + 48)));
        d += 64;
        s += 64;
        n -= 64;
    }

    while (n >= 16) {
        _mm_store_si128((__m128i *)d, _mm_loadu_si128((const __m128i *)s));
        d += 16;
        s += 16;
        n -= 16;
    }

    while (n--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0)
        return dst;

    if (d < s) {
        while (n && ((uintptr_t)d & 15)) {
            *d++ = *s++;
            n--;
        }
        while (n >= 64) {
            _mm_store_si128((__m128i *)(d + 0), _mm_loadu_si128((const __m128i *)(s + 0)));
            _mm_store_si128((__m128i *)(d + 16), _mm_loadu_si128((const __m128i *)(s + 16)));
            _mm_store_si128((__m128i *)(d + 32), _mm_loadu_si128((const __m128i *)(s + 32)));
            _mm_store_si128((__m128i *)(d + 48), _mm_loadu_si128((const __m128i *)(s + 48)));
            d += 64;
            s += 64;
            n -= 64;
        }
        while (n >= 16) {
            _mm_store_si128((__m128i *)d, _mm_loadu_si128((const __m128i *)s));
            d += 16;
            s += 16;
            n -= 16;
        }
        while (n--)
            *d++ = *s++;
    } else {
        // Backward copy: align the moving tail, then stream 16B stores downward.
        while (n && ((uintptr_t)(d + n) & 15)) {
            n--;
            d[n] = s[n];
        }
        while (n >= 64) {
            n -= 64;
            _mm_store_si128((__m128i *)(d + n + 48), _mm_loadu_si128((const __m128i *)(s + n + 48)));
            _mm_store_si128((__m128i *)(d + n + 32), _mm_loadu_si128((const __m128i *)(s + n + 32)));
            _mm_store_si128((__m128i *)(d + n + 16), _mm_loadu_si128((const __m128i *)(s + n + 16)));
            _mm_store_si128((__m128i *)(d + n), _mm_loadu_si128((const __m128i *)(s + n)));
        }
        while (n >= 16) {
            n -= 16;
            _mm_store_si128((__m128i *)(d + n), _mm_loadu_si128((const __m128i *)(s + n)));
        }
        while (n > 0) {
            n--;
            d[n] = s[n];
        }
    }
    return dst;
}

int memcmp(const void *s1, const void *s2, size_t n)
{
    const uint8_t *p1 = (const uint8_t *)s1;
    const uint8_t *p2 = (const uint8_t *)s2;
    while (n--) {
        if (*p1 != *p2)
            return *p1 - *p2;
        p1++;
        p2++;
    }
    return 0;
}

int itoa(int64_t value, char *buf, int base)
{
    if (!buf || base < 2 || base > 36)
        return 0;

    char *p = buf;
    char *p1;
    int negative = 0;
    uint64_t uvalue;

    if (value < 0 && base == 10) {
        negative = 1;
        // Avoid signed overflow for INT64_MIN.
        uvalue = (uint64_t)(-(value + 1)) + 1u;
    } else {
        uvalue = (uint64_t)value;
    }

    do {
        int digit = (int)(uvalue % (uint64_t)base);
        *p++ = (char)((digit < 10) ? ('0' + digit) : ('a' + digit - 10));
        uvalue /= (uint64_t)base;
    } while (uvalue);
    if (negative)
        *p++ = '-';
    int len = (int)(p - buf);
    *p-- = '\0';
    p1 = buf;
    while (p1 < p) {
        char tmp = *p1;
        *p1++ = *p;
        *p-- = tmp;
    }
    return len;
}

char *strdup(const char *s)
{
    const size_t size = strlen(s) + 1;
    char *copy = malloc(size);
    if (copy)
        memcpy(copy, s, size);
    return copy;
}

size_t strspn(const char *s, const char *accept)
{
    size_t length = 0;
    while (s[length] && strchr(accept, s[length]))
        length++;
    return length;
}

size_t strcspn(const char *s, const char *reject)
{
    size_t length = 0;
    while (s[length] && !strchr(reject, s[length]))
        length++;
    return length;
}

char *strpbrk(const char *s, const char *accept)
{
    while (*s) {
        if (strchr(accept, *s))
            return (char *)s;
        s++;
    }
    return NULL;
}

static char *strtok_state = NULL;
char *strtok(char *str, const char *delim)
{
    if (str == NULL)
        str = strtok_state;
    if (str == NULL)
        return NULL;
    while (*str) {
        const char *d = delim;
        while (*d) {
            if (*str == *d)
                break;
            d++;
        }
        if (*d == '\0')
            break;
        str++;
    }
    if (*str == '\0') {
        strtok_state = NULL;
        return NULL;
    }
    char *token_start = str;
    while (*str) {
        const char *d = delim;
        while (*d) {
            if (*str == *d)
                break;
            d++;
        }
        if (*d != '\0') {
            *str = '\0';
            strtok_state = str + 1;
            return token_start;
        }
        str++;
    }
    strtok_state = NULL;
    return token_start;
}

// ---- Errors ---------------------------------------------------------------------

static const char *const g_errno_messages[] = {
    [0] = "Success",
    [EPERM] = "Operation not permitted",
    [ENOENT] = "No such file or directory",
    [ESRCH] = "No such process",
    [EINTR] = "Interrupted system call",
    [EIO] = "Input/output error",
    [ENXIO] = "No such device or address",
    [E2BIG] = "Argument list too long",
    [ENOEXEC] = "Exec format error",
    [EBADF] = "Bad file descriptor",
    [ECHILD] = "No child processes",
    [EAGAIN] = "Resource temporarily unavailable",
    [ENOMEM] = "Out of memory",
    [EACCES] = "Permission denied",
    [EFAULT] = "Bad address",
    [ENOTBLK] = "Block device required",
    [EBUSY] = "Device or resource busy",
    [EEXIST] = "File exists",
    [EXDEV] = "Invalid cross-device link",
    [ENODEV] = "No such device",
    [ENOTDIR] = "Not a directory",
    [EISDIR] = "Is a directory",
    [EINVAL] = "Invalid argument",
    [ENFILE] = "Too many open files in system",
    [EMFILE] = "Too many open files",
    [ENOTTY] = "Inappropriate ioctl for device",
    [ETXTBSY] = "Text file busy",
    [EFBIG] = "File too large",
    [ENOSPC] = "No space left on device",
    [ESPIPE] = "Illegal seek",
    [EROFS] = "Read-only file system",
    [EMLINK] = "Too many links",
    [EPIPE] = "Broken pipe",
    [EDOM] = "Numerical argument out of domain",
    [ERANGE] = "Numerical result out of range",
    [EDEADLK] = "Resource deadlock avoided",
    [ENAMETOOLONG] = "File name too long",
    [ENOLCK] = "No locks available",
    [ENOSYS] = "Function not implemented",
    [ENOTEMPTY] = "Directory not empty",
    [ELOOP] = "Too many levels of symbolic links",
    [ENOMSG] = "No message of the desired type",
    [EIDRM] = "Identifier removed",
    [ENOSTR] = "Device not a stream",
    [ENODATA] = "No data available",
    [ETIME] = "Timer expired",
    [ENOSR] = "Out of streams resources",
    [ENOLINK] = "Link has been severed",
    [EPROTO] = "Protocol error",
    [EBADMSG] = "Bad message",
    [EOVERFLOW] = "Value too large for defined data type",
    [EILSEQ] = "Invalid or incomplete multibyte or wide character",
    [EUSERS] = "Too many users",
    [ENOTSOCK] = "Socket operation on non-socket",
    [EDESTADDRREQ] = "Destination address required",
    [EMSGSIZE] = "Message too long",
    [EPROTOTYPE] = "Protocol wrong type for socket",
    [ENOPROTOOPT] = "Protocol not available",
    [EPROTONOSUPPORT] = "Protocol not supported",
    [ESOCKTNOSUPPORT] = "Socket type not supported",
    [EOPNOTSUPP] = "Operation not supported",
    [EPFNOSUPPORT] = "Protocol family not supported",
    [EAFNOSUPPORT] = "Address family not supported by protocol",
    [EADDRINUSE] = "Address already in use",
    [EADDRNOTAVAIL] = "Cannot assign requested address",
    [ENETDOWN] = "Network is down",
    [ENETUNREACH] = "Network is unreachable",
    [ENETRESET] = "Network dropped connection on reset",
    [ECONNABORTED] = "Connection aborted",
    [ECONNRESET] = "Connection reset by peer",
    [ENOBUFS] = "No buffer space available",
    [EISCONN] = "Transport endpoint is already connected",
    [ENOTCONN] = "Transport endpoint is not connected",
    [ESHUTDOWN] = "Cannot send after transport endpoint shutdown",
    [ETOOMANYREFS] = "Too many references: cannot splice",
    [ETIMEDOUT] = "Connection timed out",
    [ECONNREFUSED] = "Connection refused",
    [EHOSTDOWN] = "Host is down",
    [EHOSTUNREACH] = "No route to host",
    [EALREADY] = "Operation already in progress",
    [EINPROGRESS] = "Operation now in progress",
    [ESTALE] = "Stale file handle",
    [EDQUOT] = "Disk quota exceeded",
    [ECANCELED] = "Operation canceled",
    [EOWNERDEAD] = "Owner died",
    [ENOTRECOVERABLE] = "State not recoverable",
};

char *strerror(int errnum)
{
    static char unknown[32];
    if (errnum >= 0 && (size_t)errnum < sizeof(g_errno_messages) / sizeof(g_errno_messages[0]) &&
        g_errno_messages[errnum])
        return (char *)g_errno_messages[errnum];
    snprintf(unknown, sizeof(unknown), "Unknown error %d", errnum);
    return unknown;
}
