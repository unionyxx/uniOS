#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "uosh.h"

namespace {

struct Alias
{
    char name[64];
    char value[512];
    bool in_use;
};

Alias g_aliases[64];

bool variable_name(const char *name)
{
    if (!name || (!isalpha((unsigned char)*name) && *name != '_'))
        return false;
    for (name++; *name; name++) {
        if (!isalnum((unsigned char)*name) && *name != '_')
            return false;
    }
    return true;
}

int assign_environment(char *argument)
{
    char *equals = strchr(argument, '=');
    if (!equals)
        return 0;
    *equals = '\0';
    const int result = variable_name(argument) ? setenv(argument, equals + 1, 1) : -1;
    if (result != 0)
        fprintf(stderr, "uosh: %s: invalid variable name\n", argument);
    *equals = '=';
    return result == 0 ? 1 : -1;
}

int builtin_colon(int, char **)
{
    return 0;
}

void normalize_path(const char *base, const char *path, char *output, size_t capacity)
{
    char combined[PATH_MAX * 2];
    if (path[0] == '/')
        snprintf(combined, sizeof(combined), "%s", path);
    else
        snprintf(combined, sizeof(combined), "%s/%s", base && base[0] ? base : "/", path);

    char *segments[256];
    size_t count = 0;
    char *cursor = combined;
    while (*cursor) {
        while (*cursor == '/')
            *cursor++ = '\0';
        if (!*cursor)
            break;
        char *component = cursor;
        while (*cursor && *cursor != '/')
            cursor++;
        if (*cursor)
            *cursor++ = '\0';
        if (strcmp(component, ".") == 0)
            continue;
        if (strcmp(component, "..") == 0) {
            if (count)
                count--;
            continue;
        }
        if (count < sizeof(segments) / sizeof(segments[0]))
            segments[count++] = component;
    }

    size_t length = 0;
    if (capacity)
        output[0] = '\0';
    for (size_t i = 0; i < count; i++) {
        const int written = snprintf(output + length, length < capacity ? capacity - length : 0, "/%s", segments[i]);
        if (written < 0)
            break;
        length += (size_t)written;
        if (length >= capacity)
            break;
    }
    if (!count && capacity)
        snprintf(output, capacity, "/");
}

int builtin_cd(int argc, char **argv)
{
    bool physical = false;
    int index = 1;
    while (index < argc && argv[index][0] == '-' && argv[index][1] && strcmp(argv[index], "-") != 0) {
        if (strcmp(argv[index], "--") == 0) {
            index++;
            break;
        }
        if (strcmp(argv[index], "-L") != 0 && strcmp(argv[index], "-P") != 0) {
            fprintf(stderr, "cd: usage: cd [-L|-P] [directory]\n");
            return 2;
        }
        physical = argv[index][1] == 'P';
        index++;
    }
    if (index + 1 < argc) {
        fprintf(stderr, "cd: usage: cd [-L|-P] [directory]\n");
        return 2;
    }

    const char *requested = index < argc ? argv[index] : getenv("HOME");
    if (!requested || !*requested)
        requested = "/Users/root";
    const bool previous = strcmp(requested, "-") == 0;
    if (previous) {
        requested = getenv("OLDPWD");
        if (!requested || !*requested) {
            fprintf(stderr, "cd: OLDPWD is not set\n");
            return 1;
        }
    }

    char old_pwd[PATH_MAX];
    const char *old_value = getenv("PWD");
    if (!old_value || old_value[0] != '/' || !getcwd(old_pwd, sizeof(old_pwd)))
        snprintf(old_pwd, sizeof(old_pwd), "%s", old_value && old_value[0] ? old_value : "/");
    else if (old_value)
        snprintf(old_pwd, sizeof(old_pwd), "%s", old_value);

    if (chdir(requested) != 0) {
        fprintf(stderr, "cd: %s: %s\n", requested, strerror(errno));
        return 1;
    }
    char resolved[PATH_MAX];
    if (!getcwd(resolved, sizeof(resolved))) {
        fprintf(stderr, "cd: getcwd: %s\n", strerror(errno));
        return 1;
    }
    if (!physical) {
        char logical[PATH_MAX];
        normalize_path(old_pwd, requested, logical, sizeof(logical));
        snprintf(resolved, sizeof(resolved), "%s", logical);
    }
    (void)setenv("OLDPWD", old_pwd, 1);
    (void)setenv("PWD", resolved, 1);
    if (previous)
        printf("%s\n", resolved);
    return 0;
}

int builtin_exec(int argc, char **argv)
{
    if (argc == 1)
        return 0;
    execvp(argv[1], argv + 1);
    const int error = errno;
    fprintf(stderr, "exec: %s: %s\n", argv[1], strerror(error));
    return error == ENOENT ? 127 : 126;
}

int builtin_exit(int argc, char **argv)
{
    if (argc > 2) {
        fprintf(stderr, "exit: usage: exit [status]\n");
        return 2;
    }
    int status = g_uosh_last_status;
    if (argc == 2) {
        char *end = nullptr;
        const long parsed = strtol(argv[1], &end, 10);
        if (!end || *end) {
            fprintf(stderr, "exit: %s: numeric status required\n", argv[1]);
            return 2;
        }
        status = (int)((unsigned long)parsed & 255UL);
    }
    g_uosh_last_status = status;
    g_uosh_exit_requested = true;
    return status;
}

int builtin_return(int argc, char **argv)
{
    if (g_uosh_source_depth <= 0) {
        fprintf(stderr, "return: not reading a sourced script\n");
        return 1;
    }
    if (argc > 2) {
        fprintf(stderr, "return: usage: return [status]\n");
        return 2;
    }
    int status = g_uosh_last_status;
    if (argc == 2) {
        char *end = nullptr;
        const long parsed = strtol(argv[1], &end, 10);
        if (!end || *end) {
            fprintf(stderr, "return: %s: numeric status required\n", argv[1]);
            return 2;
        }
        status = (int)((unsigned long)parsed & 255UL);
    }
    g_uosh_return_requested = true;
    return status;
}

int builtin_set(int argc, char **argv)
{
    if (argc == 1) {
        for (char **item = environ; item && *item; item++)
            printf("%s\n", *item);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        const int result = assign_environment(argv[i]);
        if (result <= 0) {
            fprintf(stderr, "set: %s: expected NAME=value\n", argv[i]);
            return result < 0 ? 1 : 2;
        }
    }
    return 0;
}

int builtin_export(int argc, char **argv)
{
    if (argc == 1) {
        for (char **item = environ; item && *item; item++)
            printf("export %s\n", *item);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (strchr(argv[i], '=')) {
            if (assign_environment(argv[i]) < 0)
                return 1;
        } else if (!variable_name(argv[i])) {
            fprintf(stderr, "export: %s: invalid variable name\n", argv[i]);
            return 1;
        }
    }
    return 0;
}

int builtin_unset(int argc, char **argv)
{
    if (argc == 1) {
        fprintf(stderr, "unset: usage: unset name ...\n");
        return 2;
    }
    for (int i = 1; i < argc; i++) {
        if (!variable_name(argv[i])) {
            fprintf(stderr, "unset: %s: invalid variable name\n", argv[i]);
            return 1;
        }
        (void)unsetenv(argv[i]);
    }
    return 0;
}

Alias *find_alias(const char *name)
{
    for (Alias &alias : g_aliases) {
        if (alias.in_use && strcmp(alias.name, name) == 0)
            return &alias;
    }
    return nullptr;
}

void print_alias(const Alias &alias)
{
    printf("alias %s='%s'\n", alias.name, alias.value);
}

int builtin_alias(int argc, char **argv)
{
    if (argc == 1) {
        for (const Alias &alias : g_aliases) {
            if (alias.in_use)
                print_alias(alias);
        }
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        char *equals = strchr(argv[i], '=');
        if (!equals) {
            Alias *alias = find_alias(argv[i]);
            if (!alias) {
                fprintf(stderr, "alias: %s: not found\n", argv[i]);
                status = 1;
            } else {
                print_alias(*alias);
            }
            continue;
        }
        *equals = '\0';
        const char *name = argv[i];
        const char *value = equals + 1;
        if (!*name || strlen(name) >= sizeof(g_aliases[0].name) || strlen(value) >= sizeof(g_aliases[0].value)) {
            fprintf(stderr, "alias: invalid or oversized alias\n");
            status = 1;
            *equals = '=';
            continue;
        }
        Alias *alias = find_alias(name);
        if (!alias) {
            for (Alias &candidate : g_aliases) {
                if (!candidate.in_use) {
                    alias = &candidate;
                    break;
                }
            }
        }
        if (!alias) {
            fprintf(stderr, "alias: too many aliases\n");
            status = 1;
        } else {
            *alias = {};
            alias->in_use = true;
            snprintf(alias->name, sizeof(alias->name), "%s", name);
            snprintf(alias->value, sizeof(alias->value), "%s", value);
        }
        *equals = '=';
    }
    return status;
}

int builtin_unalias(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "-a") == 0) {
        for (Alias &alias : g_aliases)
            alias = {};
        return 0;
    }
    if (argc == 1) {
        fprintf(stderr, "unalias: usage: unalias name ...\n");
        return 2;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        Alias *alias = find_alias(argv[i]);
        if (!alias) {
            fprintf(stderr, "unalias: %s: not found\n", argv[i]);
            status = 1;
        } else {
            *alias = {};
        }
    }
    return status;
}

int builtin_source(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "source: usage: source file\n");
        return 2;
    }
    if (g_uosh_source_depth >= 16) {
        fprintf(stderr, "source: nested source limit exceeded\n");
        return 1;
    }
    char *program = uosh_read_file(argv[1]);
    if (!program) {
        fprintf(stderr, "source: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    g_uosh_source_depth++;
    const bool previous_return = g_uosh_return_requested;
    g_uosh_return_requested = false;
    const int status = uosh_execute_program(program);
    g_uosh_return_requested = previous_return;
    g_uosh_source_depth--;
    free(program);
    return status;
}

int builtin_read(int argc, char **argv)
{
    bool raw = false;
    int index = 1;
    if (index < argc && strcmp(argv[index], "-r") == 0) {
        raw = true;
        index++;
    }
    if (index + 1 != argc || !variable_name(argv[index])) {
        fprintf(stderr, "read: usage: read [-r] name\n");
        return 2;
    }
    char line[4096];
    size_t length = 0;
    bool any = false;
    while (length + 1 < sizeof(line)) {
        char c;
        const ssize_t got = read(0, &c, 1);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (got == 0)
            break;
        any = true;
        if (c == '\n')
            break;
        if (!raw && c == '\\') {
            const ssize_t escaped = read(0, &c, 1);
            if (escaped != 1)
                break;
        }
        if (c != '\r')
            line[length++] = c;
    }
    line[length] = '\0';
    if (!any && !length)
        return 1;
    return setenv(argv[index], line, 1) == 0 ? 0 : 1;
}

int builtin_type(int argc, char **argv)
{
    if (argc == 1) {
        fprintf(stderr, "type: usage: type name ...\n");
        return 2;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        const char *name = argv[i];
        const Alias *alias = find_alias(name);
        if (alias) {
            printf("%s is aliased to '%s'\n", name, alias->value);
            continue;
        }
        if (uosh_find_builtin(name)) {
            printf("%s is a shell builtin\n", name);
            continue;
        }
        bool found = false;
        if (strchr(name, '/')) {
            if (access(name, X_OK) == 0) {
                printf("%s is %s\n", name, name);
                found = true;
            }
        } else {
            const char *path = getenv("PATH");
            if (!path)
                path = "/bin:/usr/bin";
            while (*path && !found) {
                const char *end = strchr(path, ':');
                const size_t length = end ? (size_t)(end - path) : strlen(path);
                char candidate[PATH_MAX];
                if (length)
                    snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)length, path, name);
                else
                    snprintf(candidate, sizeof(candidate), "%s", name);
                if (access(candidate, X_OK) == 0) {
                    printf("%s is %s\n", name, candidate);
                    found = true;
                    break;
                }
                if (!end)
                    break;
                path = end + 1;
            }
        }
        if (!found) {
            fprintf(stderr, "type: %s: not found\n", name);
            status = 1;
        }
    }
    return status;
}

int builtin_help(int, char **)
{
    printf("uosh - the uniOS shell\n"
           "Ordinary commands are native programs found through PATH.\n"
           "Syntax: pipelines, ;, &&, ||, &, <, >, >>, 2>, 2>>, and fd duplication.\n"
           "Scripts: if/then/elif/else/fi, while/do/done, and for/in/do/done.\n"
           "Builtins:\n");
    size_t count;
    const char *const *names = uosh_builtin_names(&count);
    for (size_t i = 0; i < count; i++)
        printf("  %s\n", names[i]);
    return 0;
}

const char *const k_builtin_names[] = {
    ":",       ".",    "alias", "bg",     "cd",  "exec",   "exit", "export",  "fg",    "help",
    "history", "jobs", "read",  "return", "set", "source", "type", "unalias", "unset",
};

int builtin_history(int argc, char **argv)
{
    if (argc != 1) {
        fprintf(stderr, "history: usage: history\n");
        return 2;
    }
    (void)argv;
    const size_t count = uosh_history_size();
    const size_t first = count > 64 ? count - 64 : 0;
    for (size_t i = first; i < count; i++)
        printf("%4zu  %s\n", i + 1, uosh_history_at(i));
    return 0;
}

} // namespace

const char *uosh_alias_value(const char *name)
{
    const Alias *alias = find_alias(name);
    return alias ? alias->value : nullptr;
}

const char *const *uosh_builtin_names(size_t *count)
{
    *count = sizeof(k_builtin_names) / sizeof(k_builtin_names[0]);
    return k_builtin_names;
}

UoshBuiltin uosh_find_builtin(const char *name)
{
    if (strcmp(name, ":") == 0)
        return builtin_colon;
    if (strcmp(name, "cd") == 0)
        return builtin_cd;
    if (strcmp(name, "exec") == 0)
        return builtin_exec;
    if (strcmp(name, "exit") == 0)
        return builtin_exit;
    if (strcmp(name, "return") == 0)
        return builtin_return;
    if (strcmp(name, "set") == 0)
        return builtin_set;
    if (strcmp(name, "export") == 0)
        return builtin_export;
    if (strcmp(name, "unset") == 0)
        return builtin_unset;
    if (strcmp(name, "alias") == 0)
        return builtin_alias;
    if (strcmp(name, "unalias") == 0)
        return builtin_unalias;
    if (strcmp(name, "source") == 0 || strcmp(name, ".") == 0)
        return builtin_source;
    if (strcmp(name, "read") == 0)
        return builtin_read;
    if (strcmp(name, "type") == 0)
        return builtin_type;
    if (strcmp(name, "help") == 0)
        return builtin_help;
    if (strcmp(name, "history") == 0)
        return builtin_history;
    if (strcmp(name, "jobs") == 0)
        return uosh_jobs_command;
    if (strcmp(name, "fg") == 0)
        return uosh_fg_command;
    if (strcmp(name, "bg") == 0)
        return uosh_bg_command;
    return nullptr;
}
