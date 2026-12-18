#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

// A test is a boolean, or a usage error when its shape is invalid.
typedef struct
{
    int argc;
    char **argv;
    int index;
    bool usage_error;
} TestParser;

static bool test_primary(TestParser *p);
static bool test_and(TestParser *p);
static bool test_or(TestParser *p);

// Only an optional sign and digits count as an integer, or out of range.
static bool test_integer(const char *text, long long *out)
{
    const char *digits = text;
    if (*digits == '+' || *digits == '-')
        digits++;
    if (*digits < '0' || *digits > '9')
        return false;
    errno = 0;
    char *end;
    long long value = strtoll(text, &end, 10);
    if (*end != '\0' || errno == ERANGE)
        return false;
    *out = value;
    return true;
}

// A unary test takes exactly one operand after its operator.
static bool test_unary(TestParser *p)
{
    if (p->index >= p->argc) {
        p->usage_error = true;
        return false;
    }
    const char *op = p->argv[p->index];
    if (op[0] != '-' || op[1] == '\0') {
        // A plain operand: true when it is not the empty string.
        p->index++;
        return op[0] != '\0';
    }
    p->index++;
    if (op[2] != '\0' || p->index >= p->argc) {
        p->usage_error = true;
        return false;
    }
    const char *value = p->argv[p->index++];
    struct stat info;
    switch (op[1]) {
        case 'b':
            return stat(value, &info) == 0 && S_ISBLK(info.st_mode);
        case 'c':
            return stat(value, &info) == 0 && S_ISCHR(info.st_mode);
        case 'd':
            return stat(value, &info) == 0 && S_ISDIR(info.st_mode);
        case 'e':
            return stat(value, &info) == 0;
        case 'f':
            return stat(value, &info) == 0 && S_ISREG(info.st_mode);
        case 'g':
            return stat(value, &info) == 0 && (info.st_mode & S_ISGID) != 0;
        case 'h':
        case 'L':
            return lstat(value, &info) == 0 && S_ISLNK(info.st_mode);
        case 'n':
            return value[0] != '\0';
        case 'p':
            return stat(value, &info) == 0 && S_ISFIFO(info.st_mode);
        case 'r':
            return access(value, R_OK) == 0;
        case 's':
            return stat(value, &info) == 0 && info.st_size > 0;
        case 'S':
            return stat(value, &info) == 0 && S_ISSOCK(info.st_mode);
        case 't': {
            long long fd;
            return test_integer(value, &fd) && fd >= 0 && fd <= INT_MAX && isatty((int)fd);
        }
        case 'u':
            return stat(value, &info) == 0 && (info.st_mode & S_ISUID) != 0;
        case 'w':
            return access(value, W_OK) == 0;
        case 'x':
            return access(value, X_OK) == 0;
        case 'z':
            return value[0] == '\0';
        default:
            p->usage_error = true;
            return false;
    }
}

// A binary relation takes two operands around its operator.
static bool test_binary(TestParser *p)
{
    if (p->index + 2 >= p->argc) {
        p->usage_error = true;
        return false;
    }
    const char *left = p->argv[p->index++];
    const char *op = p->argv[p->index++];
    const char *right = p->argv[p->index++];
    if (strcmp(op, "=") == 0)
        return strcmp(left, right) == 0;
    if (strcmp(op, "!=") == 0)
        return strcmp(left, right) != 0;

    struct stat first;
    struct stat second;
    if (strcmp(op, "-nt") == 0 || strcmp(op, "-ot") == 0) {
        const bool newer = strcmp(op, "-nt") == 0;
        const bool have_first = stat(left, &first) == 0;
        const bool have_second = stat(right, &second) == 0;
        if (!have_first || !have_second) {
            // An existing file is newer than a missing one; a missing file is
            // older than an existing one. Two missing files are unordered.
            return newer ? have_first && !have_second : !have_first && have_second;
        }
        if (first.st_mtime != second.st_mtime)
            return newer ? first.st_mtime > second.st_mtime : first.st_mtime < second.st_mtime;
        return newer ? first.st_mtim.tv_nsec > second.st_mtim.tv_nsec : first.st_mtim.tv_nsec < second.st_mtim.tv_nsec;
    }
    if (strcmp(op, "-ef") == 0) {
        return stat(left, &first) == 0 && stat(right, &second) == 0 && first.st_dev == second.st_dev &&
               first.st_ino == second.st_ino;
    }

    static const char *const operators[] = {"-eq", "-ne", "-gt", "-ge", "-lt", "-le"};
    for (size_t i = 0; i < sizeof(operators) / sizeof(operators[0]); i++) {
        if (strcmp(op, operators[i]) != 0)
            continue;
        long long a, b;
        if (!test_integer(left, &a) || !test_integer(right, &b)) {
            p->usage_error = true;
            return false;
        }
        switch (op[1]) {
            case 'e':
                return a == b;
            case 'n':
                return a != b;
            case 'g':
                return op[2] == 't' ? a > b : a >= b;
            case 'l':
                return op[2] == 't' ? a < b : a <= b;
            default:
                break;
        }
    }
    p->usage_error = true;
    return false;
}

// Whether the current argument is a binary operator.
static bool test_is_binary(const char *op)
{
    static const char *const operators[] = {"=", "!=", "-eq", "-ne", "-gt", "-ge", "-lt", "-le", "-nt", "-ot", "-ef"};
    for (size_t i = 0; i < sizeof(operators) / sizeof(operators[0]); i++) {
        if (strcmp(op, operators[i]) == 0)
            return true;
    }
    return false;
}

// A primary is a parenthesized expression, a negation, or a term.
static bool test_primary(TestParser *p)
{
    if (p->index >= p->argc) {
        p->usage_error = true;
        return false;
    }
    const char *arg = p->argv[p->index];
    if (strcmp(arg, "(") == 0) {
        p->index++;
        const bool value = test_or(p);
        if (p->usage_error)
            return false;
        if (p->index >= p->argc || strcmp(p->argv[p->index], ")") != 0) {
            p->usage_error = true;
            return false;
        }
        p->index++;
        return value;
    }
    if (strcmp(arg, "!") == 0) {
        p->index++;
        return !test_primary(p);
    }

    if (p->index + 1 < p->argc && test_is_binary(p->argv[p->index + 1]))
        return test_binary(p);
    return test_unary(p);
}

static bool test_and(TestParser *p)
{
    bool value = test_primary(p);
    while (!p->usage_error && p->index < p->argc && strcmp(p->argv[p->index], "-a") == 0) {
        p->index++;
        const bool right = test_primary(p);
        value = value && right;
    }
    return value;
}

static bool test_or(TestParser *p)
{
    bool value = test_and(p);
    while (!p->usage_error && p->index < p->argc && strcmp(p->argv[p->index], "-o") == 0) {
        p->index++;
        const bool right = test_and(p);
        value = value || right;
    }
    return value;
}

// The two-argument grammar is negation of a string, or one unary primary.
static bool test_two_arguments(char **args, bool *value)
{
    if (strcmp(args[0], "!") == 0) {
        *value = args[1][0] == '\0';
        return true;
    }
    TestParser p = {2, args, 0, false};
    *value = test_unary(&p);
    return !p.usage_error && p.index == 2;
}

COREUTIL_COMMAND(test)
{
    // Invoked as "test" or as "["; the latter must end with a closing bracket.
    if (cu_prog[0] == '[' && (argc < 2 || strcmp(argv[argc - 1], "]") != 0)) {
        cu_error("missing ']'");
        return 2;
    }
    const int end = cu_prog[0] == '[' ? argc - 1 : argc;
    if (end == optind)
        return 1;

    const int count = end - optind;
    char **args = argv + optind;
    if (count == 1) {
        // With one argument there are no operators: every nonempty string,
        // including "-n" and "!", is true.
        return args[0][0] == '\0' ? 1 : 0;
    }
    if (count == 2) {
        bool value;
        return test_two_arguments(args, &value) ? (value ? 0 : 1) : 2;
    }
    if (count == 3) {
        // Binary recognition takes precedence over a leading '!'.
        if (test_is_binary(args[1])) {
            TestParser p = {3, args, 0, false};
            const bool value = test_binary(&p);
            return p.usage_error ? 2 : (value ? 0 : 1);
        }
        if (strcmp(args[0], "!") == 0) {
            bool value;
            return test_two_arguments(args + 1, &value) ? (!value ? 0 : 1) : 2;
        }
        if (strcmp(args[0], "(") == 0 && strcmp(args[2], ")") == 0)
            return args[1][0] == '\0' ? 1 : 0;
        cu_error("binary operator expected: %s", args[1]);
        return 2;
    }

    TestParser p = {count, args, 0, false};
    const bool value = test_or(&p);
    if (p.usage_error || p.index != count) {
        cu_error("syntax error");
        return 2;
    }
    return value ? 0 : 1;
}
