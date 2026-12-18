#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-c|-C] [-d] [-s] string1 [string2]";

// The ordered characters of a set: membership, and the order in which they
// were written, since a translation maps by position.
typedef struct
{
    bool member[256];
    uint8_t order[256];
    size_t count;
    int pad_char; // SET2's [x*], or -1
} Set;

static void add(Set *set, int c)
{
    if (set->member[c])
        return;
    set->member[c] = true;
    set->order[set->count++] = (uint8_t)c;
}

// Explicit repetition is positional, so unlike an ordinary set member it can
// add the same byte more than once.
static bool repeat(Set *set, int c, size_t count)
{
    if (count > sizeof(set->order) - set->count)
        return false;
    set->member[c] = true;
    for (size_t i = 0; i < count; i++)
        set->order[set->count++] = (uint8_t)c;
    return true;
}

// One escape, which may be an octal number or one of the usual letters.
static int tr_escape(const char **text)
{
    const char *p = *text;
    if (*p != '\\')
        return -1;
    p++;
    if (*p == '\0')
        return -1;
    if (*p >= '0' && *p <= '7') {
        int value = *p++ - '0';
        for (int i = 0; i < 2 && *p >= '0' && *p <= '7'; i++)
            value = value * 8 + (*p++ - '0');
        *text = p;
        return value <= 255 ? value : -1;
    }
    const int c = (unsigned char)*p++;
    *text = p;
    switch (c) {
        case 'a':
            return '\a';
        case 'b':
            return '\b';
        case 'f':
            return '\f';
        case 'n':
            return '\n';
        case 'r':
            return '\r';
        case 't':
            return '\t';
        case 'v':
            return '\v';
        case '\\':
        case '[':
        case ']':
        case '-':
            return c;
        default:
            return c; // any other escaped character stands for itself
    }
}

static bool add_class(Set *set, const char *name)
{
    for (int c = 0; c < 256; c++) {
        bool include = false;
        if (strcmp(name, "alnum") == 0)
            include = isalnum(c);
        else if (strcmp(name, "alpha") == 0)
            include = isalpha(c);
        else if (strcmp(name, "blank") == 0)
            include = isblank(c);
        else if (strcmp(name, "cntrl") == 0)
            include = iscntrl(c);
        else if (strcmp(name, "digit") == 0)
            include = isdigit(c);
        else if (strcmp(name, "graph") == 0)
            include = isgraph(c);
        else if (strcmp(name, "lower") == 0)
            include = islower(c);
        else if (strcmp(name, "print") == 0)
            include = isprint(c);
        else if (strcmp(name, "punct") == 0)
            include = ispunct(c);
        else if (strcmp(name, "space") == 0)
            include = isspace(c);
        else if (strcmp(name, "upper") == 0)
            include = isupper(c);
        else if (strcmp(name, "xdigit") == 0)
            include = isxdigit(c);
        else
            return false;
        if (include)
            add(set, c);
    }
    return true;
}

static bool parse_set(const char *text, Set *set, bool second)
{
    memset(set, 0, sizeof(*set));
    set->pad_char = -1;
    const char *p = text;
    while (*p) {
        int first;
        if (*p == '\\') {
            first = tr_escape(&p);
            if (first < 0)
                return false;
        } else {
            first = (unsigned char)*p++;
        }
        if (first < 0)
            return false;

        if (first == '[' && *p == ':') {
            p++;
            const char *end = strstr(p, ":]");
            if (!end)
                return false;
            char name[12];
            const size_t length = (size_t)(end - p);
            if (length >= sizeof(name))
                return false;
            memcpy(name, p, length);
            name[length] = '\0';
            if (!add_class(set, name))
                return false;
            p = end + 2;
            continue;
        }
        if (first == '[' && *p != '\0' && p[1] == '*') {
            // [x*n] and [x*].
            const int repeated = (unsigned char)*p;
            p += 2;
            if (*p == ']') {
                p++;
                if (!second || set->pad_char >= 0)
                    return false; // only SET2 can be padded to SET1's length
                set->pad_char = repeated;
                continue;
            }
            size_t n = 0;
            if (*p < '0' || *p > '9')
                return false;
            while (*p >= '0' && *p <= '9') {
                n = n * 10 + (size_t)(*p++ - '0');
                if (n > sizeof(set->order))
                    return false;
            }
            if (*p != ']')
                return false;
            p++;
            if (!repeat(set, repeated, n))
                return false;
            continue;
        }
        if (*p == '-' && p[1] != '\0') {
            p++;
            int last;
            if (*p == '\\') {
                last = tr_escape(&p);
                if (last < 0)
                    return false;
            } else {
                last = (unsigned char)*p++;
            }
            if (last < first)
                return false;
            for (int c = first; c <= last; c++)
                add(set, c);
            continue;
        }
        add(set, first);
    }
    return true;
}

// Precomputes positional translation, including padding SET2 with its last
// character. Complemented sets map in ascending byte order.
static void build_map(uint8_t map[256], const Set *from, const Set *to, bool complement)
{
    for (int c = 0; c < 256; c++)
        map[c] = (uint8_t)c;
    if (complement) {
        size_t index = 0;
        for (int c = 0; c < 256; c++) {
            if (!from->member[c])
                continue;
            map[c] = to->order[index < to->count ? index : to->count - 1];
            index++;
        }
        return;
    }
    for (size_t i = 0; i < from->count; i++)
        map[from->order[i]] = to->order[i < to->count ? i : to->count - 1];
}

static bool translate(int fd, bool translate_chars, bool delete_chars, bool squeeze, const Set *from,
                      const uint8_t map[256], const Set *squeeze_set)
{
    uint8_t *input = cu_alloc(CU_IO_BYTES);
    CuBuf out = {NULL, 0, 0};
    int previous = -1;
    bool ok = true;
    for (;;) {
        const ssize_t got = read(fd, input, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (got == 0)
            break;
        for (ssize_t i = 0; i < got; i++) {
            const int c = input[i];
            if (delete_chars && from->member[c])
                continue;
            const int mapped = translate_chars ? map[c] : c;
            if (squeeze && squeeze_set->member[mapped] && mapped == previous)
                continue;
            cu_buf_putc(&out, mapped);
            previous = mapped;
        }
        if (cu_write_all(STDOUT_FILENO, out.data, out.size) != CU_COPY_OK) {
            ok = false;
            break;
        }
        out.size = 0;
    }
    if (!ok)
        cu_fail("input");
    free(input);
    free(out.data);
    return ok;
}

COREUTIL_COMMAND(tr)
{
    bool complement = false, delete_chars = false, squeeze = false;
    int option;
    while ((option = cu_getopt(argc, argv, "cCds", synopsis)) != -1) {
        if (option == 'c' || option == 'C')
            complement = true;
        else if (option == 'd')
            delete_chars = true;
        else
            squeeze = true;
    }
    // Deletion and squeezing need only SET1; a missing SET2 means no translation.
    const int operands = argc - optind;
    if (operands < 1 || operands > 2 || (operands == 1 && !delete_chars && !squeeze) ||
        (operands == 2 && delete_chars && !squeeze))
        cu_usage(synopsis);

    Set from, to;
    const bool has_second = operands == 2;
    if (!parse_set(argv[optind], &from, false)) {
        cu_error("invalid set: %s", argv[optind]);
        return 2;
    }
    if (has_second && !parse_set(argv[optind + 1], &to, true)) {
        cu_error("invalid set: %s", argv[optind + 1]);
        return 2;
    }
    if (!has_second) {
        memset(&to, 0, sizeof(to));
        to.pad_char = -1;
    }
    if (complement) {
        for (int c = 0; c < 256; c++)
            from.member[c] = !from.member[c];
    }
    // SET2's [x*] repeats its character to the length of the effective SET1.
    if (has_second && to.pad_char >= 0) {
        size_t wanted = from.count;
        if (complement) {
            wanted = 0;
            for (int c = 0; c < 256; c++)
                wanted += from.member[c] ? 1u : 0u;
        }
        if (!repeat(&to, to.pad_char, to.count < wanted ? wanted - to.count : 0) || to.count == 0) {
            cu_error("SET2 cannot be empty when it has to be padded");
            return 2;
        }
    }
    const bool translate_chars = has_second && !delete_chars;
    bool effective_from_empty = true;
    for (int c = 0; c < 256; c++)
        effective_from_empty = effective_from_empty && !from.member[c];
    if (translate_chars && !effective_from_empty && to.count == 0) {
        cu_error("SET2 cannot be empty when translation is required");
        return 2;
    }
    uint8_t map[256];
    if (translate_chars)
        build_map(map, &from, &to, complement);
    const Set *squeeze_set = has_second ? &to : &from;
    return translate(STDIN_FILENO, translate_chars, delete_chars, squeeze, &from, map, squeeze_set) ? 0 : 1;
}
