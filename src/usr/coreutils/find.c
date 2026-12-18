#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "coreutils.h"

typedef enum
{
    EXPR_AND,
    EXPR_OR,
    EXPR_NOT,
    EXPR_NAME,
    EXPR_PATH,
    EXPR_TYPE,
    EXPR_EMPTY,
    EXPR_PRINT,
    EXPR_EXEC,
    EXPR_PRUNE,
    EXPR_TRUE
} ExprType;

typedef struct Expr Expr;
struct Expr
{
    ExprType type;
    Expr *left;
    Expr *right;
    const char *text;
    bool insensitive;
    bool zero;
    char type_char;
    char **arguments;
};

typedef struct
{
    dev_t device;
    ino_t inode;
} Identity;

typedef struct
{
    Expr *expression;
    size_t min_depth;
    size_t max_depth;
    int follow; // 'P', 'H' or 'L'
    bool has_action;
    bool status;
    bool output_ok;
    CuOut output;
    Identity *ancestors;
    size_t ancestors_capacity;
} Context;

typedef struct
{
    int argc;
    char **argv;
    int index;
    Context *context;
    bool failed;
} Parser;

static Expr *new_expr(ExprType type, Expr *left, Expr *right)
{
    Expr *expression = cu_alloc(sizeof(*expression));
    memset(expression, 0, sizeof(*expression));
    expression->type = type;
    expression->left = left;
    expression->right = right;
    return expression;
}

static void free_expr(Expr *expression)
{
    if (!expression)
        return;
    free_expr(expression->left);
    free_expr(expression->right);
    free(expression->arguments);
    free(expression);
}

static unsigned char fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

// Returns the byte after a valid bracket expression, or NULL when it should
// be treated as a literal '['.
static const char *glob_class(const char *pattern, unsigned char c, bool insensitive, bool *matched)
{
    const char *p = pattern + 1;
    bool negated = false;
    if (*p == '!' || *p == '^') {
        negated = true;
        p++;
    }
    bool member = false;
    bool first = true;
    bool closed = false;
    unsigned char value = insensitive ? fold(c) : c;
    while (*p) {
        if (*p == ']' && !first) {
            closed = true;
            p++;
            break;
        }
        first = false;
        unsigned char lo;
        if (*p == '\\' && p[1])
            p++;
        lo = (unsigned char)*p++;
        if (*p == '-' && p[1] && p[1] != ']') {
            p++;
            if (*p == '\\' && p[1])
                p++;
            const unsigned char hi = (unsigned char)*p++;
            const unsigned char low_fold = insensitive ? fold(lo) : lo;
            const unsigned char high_fold = insensitive ? fold(hi) : hi;
            if (low_fold <= value && value <= high_fold)
                member = true;
        } else {
            const unsigned char literal = insensitive ? fold(lo) : lo;
            if (literal == value)
                member = true;
        }
    }
    if (!closed)
        return NULL;
    *matched = negated ? !member : member;
    return p;
}

// Shell-style '*', '?', brackets and backslash quoting. For find -path, '*'
// deliberately crosses slash boundaries.
static bool glob_match(const char *pattern, const char *text, bool insensitive)
{
    const char *star_pattern = NULL;
    const char *star_text = NULL;
    while (*text) {
        if (*pattern == '*') {
            while (*pattern == '*')
                pattern++;
            star_pattern = pattern;
            star_text = text;
            continue;
        }
        bool matches = false;
        const char *next = pattern;
        if (*pattern == '?') {
            matches = true;
            next++;
        } else if (*pattern == '[') {
            next = glob_class(pattern, (unsigned char)*text, insensitive, &matches);
            if (!next) {
                matches = *text == '[';
                next = pattern + 1;
            }
        } else {
            unsigned char literal = (unsigned char)*pattern;
            if (literal == '\\' && pattern[1])
                literal = (unsigned char)*++pattern;
            next = pattern + 1;
            matches = literal != '\0' &&
                      (insensitive ? fold(literal) == fold((unsigned char)*text) : literal == (unsigned char)*text);
        }
        if (matches) {
            pattern = next;
            text++;
            continue;
        }
        if (!star_pattern)
            return false;
        pattern = star_pattern;
        text = ++star_text;
    }
    while (*pattern == '*')
        pattern++;
    return *pattern == '\0';
}

static char *base_name(const char *path)
{
    const size_t length = strlen(path);
    size_t end = length;
    while (end > 1 && path[end - 1] == '/')
        end--;
    if (end == 1 && path[0] == '/')
        return strdup("/");
    size_t start = end;
    while (start > 0 && path[start - 1] != '/')
        start--;
    char *name = cu_alloc(end - start + 1);
    memcpy(name, path + start, end - start);
    name[end - start] = '\0';
    return name;
}

static int run_exec(const Expr *expression, const char *path, Context *context)
{
    const pid_t child = fork();
    if (child == 0) {
        size_t count = 0;
        while (expression->arguments[count])
            count++;
        char **arguments = cu_alloc((count + 1) * sizeof(*arguments));
        for (size_t i = 0; i < count; i++)
            arguments[i] = strcmp(expression->arguments[i], "{}") == 0 ? (char *)path : expression->arguments[i];
        arguments[count] = NULL;
        execvp(arguments[0], arguments);
        cu_fail(arguments[0]);
        _exit(errno == ENOENT ? 127 : 126);
    }
    if (child < 0) {
        cu_fail("fork");
        context->status = true;
        return 0;
    }
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child) {
        cu_fail("waitpid");
        context->status = true;
        return 0;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int evaluate(const Expr *expression, const char *path, const struct stat *info, Context *context, bool *prune)
{
    switch (expression->type) {
        case EXPR_AND:
            return evaluate(expression->left, path, info, context, prune) &&
                   evaluate(expression->right, path, info, context, prune);
        case EXPR_OR:
            return evaluate(expression->left, path, info, context, prune) ||
                   evaluate(expression->right, path, info, context, prune);
        case EXPR_NOT:
            return !evaluate(expression->left, path, info, context, prune);
        case EXPR_NAME: {
            char *name = base_name(path);
            const bool matched = glob_match(expression->text, name, expression->insensitive);
            free(name);
            return matched;
        }
        case EXPR_PATH:
            return glob_match(expression->text, path, expression->insensitive);
        case EXPR_TYPE:
            switch (expression->type_char) {
                case 'b':
                    return S_ISBLK(info->st_mode);
                case 'c':
                    return S_ISCHR(info->st_mode);
                case 'd':
                    return S_ISDIR(info->st_mode);
                case 'f':
                    return S_ISREG(info->st_mode);
                case 'l':
                    return S_ISLNK(info->st_mode);
                case 'p':
                    return S_ISFIFO(info->st_mode);
                case 's':
                    return S_ISSOCK(info->st_mode);
                default:
                    return 0;
            }
        case EXPR_EMPTY:
            if (S_ISREG(info->st_mode))
                return info->st_size == 0;
            if (!S_ISDIR(info->st_mode))
                return 0;
            {
                DIR *directory = opendir(path);
                if (!directory) {
                    cu_fail(path);
                    context->status = true;
                    return 0;
                }
                bool empty = true;
                for (;;) {
                    errno = 0;
                    struct dirent *entry = readdir(directory);
                    if (!entry) {
                        if (errno) {
                            cu_fail(path);
                            context->status = true;
                        }
                        break;
                    }
                    if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
                        empty = false;
                        break;
                    }
                }
                closedir(directory);
                return empty;
            }
        case EXPR_PRINT:
            if (!cu_out_puts(&context->output, path) ||
                !cu_out_putc(&context->output, expression->zero ? '\0' : '\n')) {
                context->output_ok = false;
                cu_fail("stdout");
                context->status = true;
            }
            return 1;
        case EXPR_EXEC:
            return run_exec(expression, path, context);
        case EXPR_PRUNE:
            *prune = true;
            return 1;
        case EXPR_TRUE:
            return 1;
    }
    return 0;
}

static Expr *parse_or(Parser *parser);

static const char *take_argument(Parser *parser)
{
    if (parser->index == parser->argc) {
        cu_error("missing expression operand");
        parser->failed = true;
        return NULL;
    }
    return parser->argv[parser->index++];
}

static Expr *parse_primary(Parser *parser)
{
    const char *token = take_argument(parser);
    if (!token)
        return NULL;
    if (strcmp(token, "(") == 0) {
        Expr *inside = parse_or(parser);
        if (!inside)
            return NULL;
        const char *close = take_argument(parser);
        if (!close || strcmp(close, ")") != 0) {
            if (close)
                cu_error("expected ')', got %s", close);
            free_expr(inside);
            parser->failed = true;
            return NULL;
        }
        return inside;
    }
    if (strcmp(token, "-name") == 0 || strcmp(token, "-iname") == 0 || strcmp(token, "-path") == 0) {
        const char *pattern = take_argument(parser);
        if (!pattern)
            return NULL;
        Expr *expression = new_expr(token[1] == 'p' ? EXPR_PATH : EXPR_NAME, NULL, NULL);
        expression->text = pattern;
        expression->insensitive = token[1] == 'i';
        return expression;
    }
    if (strcmp(token, "-type") == 0) {
        const char *type = take_argument(parser);
        if (!type)
            return NULL;
        if (type[0] == '\0' || type[1] != '\0' || !strchr("bcdflps", type[0])) {
            cu_error("invalid file type: %s", type);
            parser->failed = true;
            return NULL;
        }
        Expr *expression = new_expr(EXPR_TYPE, NULL, NULL);
        expression->type_char = type[0];
        return expression;
    }
    if (strcmp(token, "-empty") == 0)
        return new_expr(EXPR_EMPTY, NULL, NULL);
    if (strcmp(token, "-prune") == 0)
        return new_expr(EXPR_PRUNE, NULL, NULL);
    if (strcmp(token, "-print") == 0 || strcmp(token, "-print0") == 0) {
        Expr *expression = new_expr(EXPR_PRINT, NULL, NULL);
        expression->zero = token[6] != '\0';
        parser->context->has_action = true;
        return expression;
    }
    if (strcmp(token, "-exec") == 0) {
        const int first = parser->index;
        while (parser->index < parser->argc && strcmp(parser->argv[parser->index], ";") != 0)
            parser->index++;
        if (parser->index == first || parser->index == parser->argc) {
            cu_error("-exec requires a command and a terminating ';'");
            parser->failed = true;
            return NULL;
        }
        Expr *expression = new_expr(EXPR_EXEC, NULL, NULL);
        const size_t count = (size_t)(parser->index - first);
        expression->arguments = cu_alloc((count + 1) * sizeof(*expression->arguments));
        for (size_t i = 0; i < count; i++)
            expression->arguments[i] = parser->argv[first + (int)i];
        expression->arguments[count] = NULL;
        parser->index++; // ';'
        parser->context->has_action = true;
        return expression;
    }
    if (strcmp(token, "-mindepth") == 0 || strcmp(token, "-maxdepth") == 0) {
        const char *number = take_argument(parser);
        if (!number)
            return NULL;
        uint64_t depth;
        if (!cu_parse_u64(number, &depth))
            cu_bad_number("directory depth", number);
        if (token[2] == 'i')
            parser->context->min_depth = depth > SIZE_MAX ? SIZE_MAX : (size_t)depth;
        else
            parser->context->max_depth = depth > SIZE_MAX ? SIZE_MAX : (size_t)depth;
        return new_expr(EXPR_TRUE, NULL, NULL);
    }
    cu_error("unknown predicate: %s", token);
    parser->failed = true;
    return NULL;
}

static Expr *parse_unary(Parser *parser)
{
    if (parser->index < parser->argc &&
        (strcmp(parser->argv[parser->index], "!") == 0 || strcmp(parser->argv[parser->index], "-not") == 0)) {
        parser->index++;
        Expr *inside = parse_unary(parser);
        return inside ? new_expr(EXPR_NOT, inside, NULL) : NULL;
    }
    return parse_primary(parser);
}

static bool and_operator(const char *token)
{
    return strcmp(token, "-a") == 0 || strcmp(token, "-and") == 0;
}

static bool or_operator(const char *token)
{
    return strcmp(token, "-o") == 0 || strcmp(token, "-or") == 0;
}

static Expr *parse_and(Parser *parser)
{
    Expr *left = parse_unary(parser);
    if (!left)
        return NULL;
    while (parser->index < parser->argc && strcmp(parser->argv[parser->index], ")") != 0 &&
           !or_operator(parser->argv[parser->index])) {
        if (and_operator(parser->argv[parser->index]))
            parser->index++;
        Expr *right = parse_unary(parser);
        if (!right) {
            free_expr(left);
            return NULL;
        }
        left = new_expr(EXPR_AND, left, right);
    }
    return left;
}

static Expr *parse_or(Parser *parser)
{
    Expr *left = parse_and(parser);
    if (!left)
        return NULL;
    while (parser->index < parser->argc && or_operator(parser->argv[parser->index])) {
        parser->index++;
        Expr *right = parse_and(parser);
        if (!right) {
            free_expr(left);
            return NULL;
        }
        left = new_expr(EXPR_OR, left, right);
    }
    return left;
}

typedef struct
{
    char **items;
    size_t count;
    size_t capacity;
} Names;

static int compare_names(const void *a, const void *b)
{
    const char *const *left = a;
    const char *const *right = b;
    return strcmp(*left, *right);
}

static bool read_names(DIR *directory, Names *names)
{
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry)
            return errno == 0;
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        if (names->count == names->capacity) {
            const size_t capacity = names->capacity ? names->capacity * 2 : 32;
            char **grown = realloc(names->items, capacity * sizeof(*names->items));
            if (!grown) {
                cu_error("out of memory");
                exit(1);
            }
            names->items = grown;
            names->capacity = capacity;
        }
        names->items[names->count] = strdup(entry->d_name);
        if (!names->items[names->count]) {
            cu_error("out of memory");
            exit(1);
        }
        names->count++;
    }
}

static char *child_path(const char *path, const char *name)
{
    const size_t path_length = strlen(path);
    const size_t name_length = strlen(name);
    const bool slash = path_length > 0 && path[path_length - 1] == '/';
    if (path_length > SIZE_MAX - name_length - (slash ? 1 : 2)) {
        cu_error("path is too long");
        exit(1);
    }
    char *child = cu_alloc(path_length + name_length + (slash ? 1 : 2));
    memcpy(child, path, path_length);
    size_t at = path_length;
    if (!slash)
        child[at++] = '/';
    memcpy(child + at, name, name_length + 1);
    return child;
}

static bool ancestor_has(const Context *context, const struct stat *info, size_t depth)
{
    for (size_t i = 0; i < depth; i++) {
        if (context->ancestors[i].device == info->st_dev && context->ancestors[i].inode == info->st_ino)
            return true;
    }
    return false;
}

static void visit(const char *path, size_t depth, bool root, Context *context)
{
    if (!context->output_ok)
        return;
    struct stat info;
    const bool follow = context->follow == 'L' || (context->follow == 'H' && root);
    if ((follow ? stat(path, &info) : lstat(path, &info)) != 0) {
        cu_fail(path);
        context->status = true;
        return;
    }
    bool prune = false;
    if (depth >= context->min_depth)
        (void)evaluate(context->expression, path, &info, context, &prune);
    if (!S_ISDIR(info.st_mode) || prune || depth >= context->max_depth || !context->output_ok)
        return;
    if (ancestor_has(context, &info, depth)) {
        errno = ELOOP;
        cu_fail(path);
        context->status = true;
        return;
    }
    if (depth == context->ancestors_capacity) {
        const size_t capacity = context->ancestors_capacity ? context->ancestors_capacity * 2 : 16;
        Identity *grown = realloc(context->ancestors, capacity * sizeof(*context->ancestors));
        if (!grown) {
            cu_error("out of memory");
            exit(1);
        }
        context->ancestors = grown;
        context->ancestors_capacity = capacity;
    }
    context->ancestors[depth] = (Identity){info.st_dev, info.st_ino};

    DIR *directory = opendir(path);
    if (!directory) {
        cu_fail(path);
        context->status = true;
        return;
    }
    Names names = {0};
    const bool read_ok = read_names(directory, &names);
    if (!read_ok) {
        cu_fail(path);
        context->status = true;
    }
    if (closedir(directory) != 0) {
        cu_fail(path);
        context->status = true;
    }
    if (names.count > 1)
        qsort(names.items, names.count, sizeof(*names.items), compare_names);
    for (size_t i = 0; i < names.count; i++) {
        char *child = child_path(path, names.items[i]);
        visit(child, depth + 1, false, context);
        free(child);
        free(names.items[i]);
        if (!context->output_ok) {
            for (size_t j = i + 1; j < names.count; j++)
                free(names.items[j]);
            break;
        }
    }
    free(names.items);
}

static bool expression_token(const char *argument)
{
    return strcmp(argument, "!") == 0 || strcmp(argument, "(") == 0 || (argument[0] == '-' && argument[1] != '\0');
}

COREUTIL_COMMAND(find)
{
    Context context = {0};
    context.follow = 'P';
    context.max_depth = SIZE_MAX;
    context.output_ok = true;
    int index = 1;
    while (index < argc) {
        if (strcmp(argv[index], "-H") == 0 || strcmp(argv[index], "-L") == 0 || strcmp(argv[index], "-P") == 0) {
            context.follow = argv[index][1];
            index++;
            continue;
        }
        break;
    }
    bool ended_options = false;
    if (index < argc && strcmp(argv[index], "--") == 0) {
        ended_options = true;
        index++;
    }
    const int first_root = index;
    while (index < argc) {
        if (expression_token(argv[index]) && (!ended_options || index > first_root))
            break;
        index++;
        ended_options = false;
    }
    const int root_count = index - first_root;

    Parser parser = {argc, argv, index, &context, false};
    if (index < argc) {
        context.expression = parse_or(&parser);
        if (!parser.failed && parser.index != argc) {
            cu_error("unexpected expression operand: %s", argv[parser.index]);
            parser.failed = true;
        }
    }
    if (parser.failed || (index < argc && !context.expression)) {
        free_expr(context.expression);
        return 2;
    }
    if (!context.expression)
        context.expression = new_expr(EXPR_PRINT, NULL, NULL);
    else if (!context.has_action) {
        Expr *print = new_expr(EXPR_PRINT, NULL, NULL);
        context.expression = new_expr(EXPR_AND, context.expression, print);
    }

    cu_out_init(&context.output, STDOUT_FILENO);
    if (root_count == 0) {
        visit(".", 0, true, &context);
    } else {
        for (int i = 0; i < root_count; i++)
            visit(argv[first_root + i], 0, true, &context);
    }
    if (!cu_out_flush(&context.output)) {
        cu_fail("stdout");
        context.status = true;
    }
    cu_out_destroy(&context.output);
    free(context.ancestors);
    free_expr(context.expression);
    return context.status ? 1 : 0;
}
