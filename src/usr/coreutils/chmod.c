#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "coreutils.h"

static const char synopsis[] = "[-Rf] mode file ...";

typedef struct
{
    uint32_t who;
    char operation;
    const char *permissions;
    size_t length;
} ModeClause;

typedef struct
{
    ModeClause clauses[32];
    size_t count;
    mode_t octal;
    mode_t umask;
    bool use_octal;
    bool recursive;
    bool force;
} ChmodContext;

enum
{
    WHO_USER = 1,
    WHO_GROUP = 2,
    WHO_OTHER = 4,
    WHO_ALL = 8
};

static bool parse_octal(const char *text, mode_t *out)
{
    if (*text == '\0')
        return false;
    unsigned int mode = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '7')
            return false;
        mode = mode * 8 + (unsigned int)(*text - '0');
        if (mode > 07777)
            return false;
    }
    *out = (mode_t)mode;
    return true;
}

static bool parse_clauses(ChmodContext *context, const char *text)
{
    while (*text) {
        if (context->count == sizeof(context->clauses) / sizeof(context->clauses[0]))
            return false;
        ModeClause *clause = &context->clauses[context->count];
        clause->who = 0;
        for (;;) {
            if (*text == 'u')
                clause->who |= WHO_USER;
            else if (*text == 'g')
                clause->who |= WHO_GROUP;
            else if (*text == 'o')
                clause->who |= WHO_OTHER;
            else if (*text == 'a')
                clause->who |= WHO_ALL;
            else
                break;
            text++;
        }
        if (*text != '+' && *text != '-' && *text != '=')
            return false;
        clause->operation = *text++;
        clause->permissions = text;
        while (*text && *text != ',') {
            if (!strchr("rwxXst", *text))
                return false;
            text++;
        }
        clause->length = (size_t)(text - clause->permissions);
        context->count++;
        if (*text == ',') {
            text++;
            if (*text == '\0')
                return false;
        }
    }
    return context->count != 0;
}

static mode_t apply_clause(mode_t mode, const ModeClause *clause, bool directory, mode_t umask)
{
    mode_t selected = 0;
    if (clause->who & (WHO_USER | WHO_ALL))
        selected |= 0700;
    if (clause->who & (WHO_GROUP | WHO_ALL))
        selected |= 0070;
    if (clause->who & (WHO_OTHER | WHO_ALL))
        selected |= 0007;
    if (selected == 0) {
        selected = 0777;
        if (clause->operation == '+')
            selected &= ~umask;
    }

    mode_t permissions = 0;
    mode_t special = 0;
    for (size_t i = 0; i < clause->length; i++) {
        const char c = clause->permissions[i];
        if (c == 'r')
            permissions |= 0444;
        else if (c == 'w')
            permissions |= 0222;
        else if (c == 'x' || (c == 'X' && (directory || (mode & 0111))))
            permissions |= 0111;
        else if (c == 's') {
            if (clause->who & (WHO_USER | WHO_ALL))
                special |= S_ISUID;
            if (clause->who & (WHO_GROUP | WHO_ALL))
                special |= S_ISGID;
        } else if (c == 't') {
            special |= S_ISVTX;
        }
    }
    if (selected != 0777)
        permissions &= selected;

    if (clause->operation == '=') {
        mode &= ~(selected | (clause->who == 0 ? (S_ISUID | S_ISGID | S_ISVTX) : 0));
        if (clause->who & (WHO_USER | WHO_ALL))
            mode &= ~S_ISUID;
        if (clause->who & (WHO_GROUP | WHO_ALL))
            mode &= ~S_ISGID;
        if (clause->who != 0)
            mode &= ~S_ISVTX;
    }
    if (clause->operation == '-')
        mode &= ~(permissions | special);
    else
        mode |= permissions | special;
    return mode;
}

static bool change_mode(const char *path, void *raw)
{
    const ChmodContext *context = raw;
    struct stat info;
    if (stat(path, &info) != 0) {
        if (!context->force)
            cu_fail(path);
        return false;
    }
    mode_t mode = context->use_octal ? context->octal : info.st_mode;
    if (!context->use_octal) {
        for (size_t i = 0; i < context->count; i++)
            mode = apply_clause(mode, &context->clauses[i], S_ISDIR(info.st_mode), context->umask);
    }
    if (chmod(path, mode & 07777) == 0)
        return true;
    if (!context->force)
        cu_fail(path);
    return false;
}

COREUTIL_COMMAND(chmod)
{
    ChmodContext context = {0};
    int option;
    while ((option = cu_getopt(argc, argv, "Rf", synopsis)) != -1) {
        if (option == 'R')
            context.recursive = true;
        else
            context.force = true;
    }
    if (optind + 1 >= argc)
        cu_usage(synopsis);

    const char *mode = argv[optind++];
    if (mode[0] >= '0' && mode[0] <= '7') {
        context.use_octal = true;
        if (!parse_octal(mode, &context.octal)) {
            cu_error("invalid mode: %s", mode);
            return 2;
        }
    } else if (!parse_clauses(&context, mode)) {
        cu_error("invalid mode: %s", mode);
        return 2;
    }
    context.umask = umask(0);
    umask(context.umask);

    int status = 0;
    for (int i = optind; i < argc; i++) {
        if (!cu_apply_tree(argv[i], context.recursive, 0, change_mode, &context))
            status = 1;
    }
    return status;
}
