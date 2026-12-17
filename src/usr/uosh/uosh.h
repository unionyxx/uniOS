#pragma once

#include <signal.h>
#include <stddef.h>
#include <sys/types.h>

// uosh owns shell syntax and process composition. Ordinary commands are
// resolved by execvp and implemented by native programs, not by the shell.

enum class UoshTokenKind : unsigned char
{
    Word,
    Pipe,
    Background,
    AndIf,
    OrIf,
    Semicolon,
    Newline,
    Redirect,
    RedirectDup,
};

struct UoshToken
{
    UoshTokenKind kind;
    char *text;
    int fd;
    int target_fd;
    bool append;
};

struct UoshTokens
{
    UoshToken *items;
    size_t count;
    size_t capacity;
};

struct UoshFields
{
    char **items;
    size_t count;
    size_t capacity;
};

extern int g_uosh_last_status;
extern int g_uosh_argc;
extern char **g_uosh_argv;
extern int g_uosh_source_depth;
extern bool g_uosh_interactive;
extern bool g_uosh_exit_requested;
extern bool g_uosh_return_requested;
extern volatile sig_atomic_t g_uosh_sigint_pending;

bool uosh_lex(const char *input, UoshTokens *out, char *error, size_t error_size);
void uosh_tokens_free(UoshTokens *tokens);
char *uosh_expand_word(const char *raw);
bool uosh_expand_fields(const char *raw, UoshFields *fields);
void uosh_fields_free(UoshFields *fields);
bool uosh_token_is(const UoshToken &token, const char *word);

int uosh_execute_program(const char *input);
char *uosh_read_file(const char *path);

using UoshBuiltin = int (*)(int argc, char **argv);
UoshBuiltin uosh_find_builtin(const char *name);
const char *const *uosh_builtin_names(size_t *count);
const char *uosh_alias_value(const char *name);

using UoshJobCleanup = void (*)(void *context);
bool uosh_job_track(const char *command, const pid_t *pids, int count, pid_t pgid, bool background,
                    UoshJobCleanup cleanup = nullptr, void *cleanup_context = nullptr);
void uosh_job_reap();
int uosh_jobs_command(int argc, char **argv);
int uosh_fg_command(int argc, char **argv);
int uosh_bg_command(int argc, char **argv);

void uosh_print_prompt();
bool uosh_read_interactive(char *buffer, size_t capacity);
void uosh_history_add(const char *line);
size_t uosh_history_size();
const char *uosh_history_at(size_t index);
