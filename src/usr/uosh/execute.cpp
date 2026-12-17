#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "uosh.h"

namespace {

constexpr int kMaxStages = 32;
constexpr int kMaxRedirections = 32;

struct WordList
{
    char **items;
    int count;
    int capacity;
};

struct Redirection
{
    int fd;
    int target_fd;
    bool append;
    bool duplicate;
    const char *path;
};

struct SimpleCommand
{
    WordList words;
    Redirection redirections[kMaxRedirections];
    int redirection_count;
};

struct CommandStorage
{
    SimpleCommand commands[kMaxStages];
    int count;
};

struct Stage
{
    size_t first;
    size_t last;
};

bool word_push(WordList &list, char *word)
{
    if (list.count < 0 || list.capacity < list.count)
        return false;
    if (list.count + 1 >= list.capacity) {
        int capacity = list.capacity ? list.capacity * 2 : 8;
        if (capacity < list.count + 2)
            capacity = list.count + 2;
        void *memory = realloc((void *)list.items, (size_t)capacity * sizeof(char *));
        if (!memory)
            return false;
        list.items = static_cast<char **>(memory);
        list.capacity = capacity;
    }
    list.items[list.count++] = word;
    list.items[list.count] = nullptr;
    return true;
}

void words_free(WordList &list)
{
    for (int i = 0; i < list.count; i++)
        free(list.items[i]);
    free((void *)list.items);
    list = {};
}

char *duplicate_text(const char *text)
{
    const size_t length = strlen(text);
    char *copy = static_cast<char *>(malloc(length + 1));
    if (copy)
        memcpy(copy, text, length + 1);
    return copy;
}

bool assignment_word(const char *word)
{
    const char *equals = strchr(word, '=');
    if (!equals || equals == word)
        return false;
    if (!isalpha((unsigned char)word[0]) && word[0] != '_')
        return false;
    for (const char *p = word + 1; p < equals; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_')
            return false;
    }
    return true;
}

int command_index(const WordList &words)
{
    int index = 0;
    while (index < words.count && assignment_word(words.items[index]))
        index++;
    return index;
}

void command_free(SimpleCommand &command)
{
    words_free(command.words);
    command.redirection_count = 0;
}

void command_storage_cleanup(void *context)
{
    CommandStorage *storage = static_cast<CommandStorage *>(context);
    for (int i = 0; i < storage->count; i++)
        command_free(storage->commands[i]);
    free(storage);
}

bool append_expanded_words(WordList &list, const char *raw)
{
    UoshFields fields;
    if (!uosh_expand_fields(raw, &fields))
        return false;
    for (size_t i = 0; i < fields.count; i++) {
        if (!word_push(list, fields.items[i])) {
            uosh_fields_free(&fields);
            return false;
        }
        fields.items[i] = nullptr;
    }
    uosh_fields_free(&fields);
    return true;
}

bool build_command(const UoshTokens &tokens, const Stage &stage, SimpleCommand &command)
{
    for (size_t i = stage.first; i < stage.last; i++) {
        const UoshToken &token = tokens.items[i];
        if (token.kind == UoshTokenKind::Redirect || token.kind == UoshTokenKind::RedirectDup) {
            if (command.redirection_count == kMaxRedirections) {
                fprintf(stderr, "uosh: too many redirections\n");
                return false;
            }
            Redirection &redirection = command.redirections[command.redirection_count++];
            redirection.fd = token.fd;
            redirection.target_fd = token.target_fd;
            redirection.append = token.append;
            redirection.duplicate = token.kind == UoshTokenKind::RedirectDup;
            redirection.path = nullptr;
            if (!redirection.duplicate) {
                i++;
                if (i >= stage.last || tokens.items[i].kind != UoshTokenKind::Word) {
                    fprintf(stderr, "uosh: redirection needs a file name\n");
                    return false;
                }
                redirection.path = tokens.items[i].text;
            }
            continue;
        }
        if (token.kind != UoshTokenKind::Word) {
            fprintf(stderr, "uosh: unexpected operator in command\n");
            return false;
        }
        if (!append_expanded_words(command.words, token.text)) {
            fprintf(stderr, "uosh: expansion failed: %s\n", strerror(errno));
            return false;
        }
    }
    return true;
}

bool expand_aliases(SimpleCommand &command)
{
    for (int depth = 0; depth < 8; depth++) {
        if (command.words.count == 0 || !command.words.items)
            return true;
        const int index = command_index(command.words);
        if (index == command.words.count)
            return true;
        const char *value = uosh_alias_value(command.words.items[index]);
        if (!value)
            return true;

        UoshTokens alias_tokens;
        char error[128];
        if (!uosh_lex(value, &alias_tokens, error, sizeof(error))) {
            fprintf(stderr, "uosh: alias %s: %s\n", command.words.items[index], error);
            return false;
        }
        WordList replacement = {};
        bool valid = true;
        for (int i = 0; i < index; i++) {
            if (!word_push(replacement, command.words.items[i]))
                valid = false;
        }
        for (size_t i = 0; valid && i < alias_tokens.count; i++) {
            if (alias_tokens.items[i].kind != UoshTokenKind::Word) {
                fprintf(stderr, "uosh: alias %s: operators are not supported in alias values\n",
                        command.words.items[index]);
                valid = false;
                break;
            }
            if (!append_expanded_words(replacement, alias_tokens.items[i].text))
                valid = false;
        }
        for (int i = index + 1; valid && i < command.words.count; i++) {
            if (!word_push(replacement, command.words.items[i]))
                valid = false;
        }
        uosh_tokens_free(&alias_tokens);
        if (!valid) {
            // Pointers already moved into replacement must not be freed twice.
            for (int i = 0; i < replacement.count; i++) {
                for (int j = 0; j < command.words.count; j++) {
                    if (replacement.items[i] == command.words.items[j])
                        command.words.items[j] = nullptr;
                }
            }
            words_free(replacement);
            for (int i = 0; i < command.words.count; i++)
                free(command.words.items[i]);
            free((void *)command.words.items);
            command.words = {};
            return false;
        }

        free(command.words.items[index]);
        free((void *)command.words.items);
        command.words = replacement;
    }
    fprintf(stderr, "uosh: alias expansion is recursive\n");
    return false;
}

bool prepare_command(const UoshTokens &tokens, const Stage &stage, SimpleCommand &command)
{
    if (!build_command(tokens, stage, command)) {
        command_free(command);
        return false;
    }
    if (!expand_aliases(command)) {
        command_free(command);
        return false;
    }
    return true;
}

int apply_assignments(const SimpleCommand &command, int index)
{
    for (int i = 0; i < index; i++) {
        char *assignment = command.words.items[i];
        char *equals = strchr(assignment, '=');
        *equals = '\0';
        const int result = setenv(assignment, equals + 1, 1);
        if (result != 0)
            fprintf(stderr, "uosh: %s: %s\n", assignment, strerror(errno));
        *equals = '=';
        if (result != 0)
            return 1;
    }
    return 0;
}

struct SavedFd
{
    int fd;
    int saved;
};

bool save_descriptor(SavedFd *saved, int &count, int fd)
{
    if (!saved)
        return true;
    for (int i = 0; i < count; i++) {
        if (saved[i].fd == fd)
            return true;
    }
    const int copy = dup(fd);
    if (copy < 0)
        return false;
    saved[count].fd = fd;
    saved[count].saved = copy;
    count++;
    return true;
}

void restore_descriptors(SavedFd *saved, int count)
{
    for (int i = count - 1; i >= 0; i--) {
        (void)dup2(saved[i].saved, saved[i].fd);
        close(saved[i].saved);
    }
}

bool apply_redirections(const SimpleCommand &command, SavedFd *saved, int &saved_count)
{
    for (int i = 0; i < command.redirection_count; i++) {
        const Redirection &redirection = command.redirections[i];
        if (!save_descriptor(saved, saved_count, redirection.fd)) {
            fprintf(stderr, "uosh: dup: %s\n", strerror(errno));
            return false;
        }
        if (redirection.duplicate) {
            if (dup2(redirection.target_fd, redirection.fd) < 0) {
                fprintf(stderr, "uosh: dup2: %s\n", strerror(errno));
                return false;
            }
            continue;
        }
        char *path = uosh_expand_word(redirection.path);
        if (!path) {
            fprintf(stderr, "uosh: redirection expansion failed\n");
            return false;
        }
        const int flags =
            redirection.fd == 0 ? O_RDONLY : O_WRONLY | O_CREAT | (redirection.append ? O_APPEND : O_TRUNC);
        const int opened = open(path, flags, 0644);
        if (opened < 0) {
            fprintf(stderr, "uosh: %s: %s\n", path, strerror(errno));
            free(path);
            return false;
        }
        const int result = dup2(opened, redirection.fd);
        const int error = errno;
        close(opened);
        free(path);
        if (result < 0) {
            fprintf(stderr, "uosh: dup2: %s\n", strerror(error));
            return false;
        }
    }
    return true;
}

void restore_child_signals()
{
    struct sigaction reset = {};
    (void)sigaction(SIGINT, &reset, nullptr);
    (void)sigaction(SIGTSTP, &reset, nullptr);
    (void)sigaction(SIGTTIN, &reset, nullptr);
    (void)sigaction(SIGTTOU, &reset, nullptr);
}

void append_description(char *output, size_t capacity, const char *text)
{
    const size_t length = strlen(output);
    if (length >= capacity)
        return;
    snprintf(output + length, capacity - length, "%s%s", length ? " " : "", text);
}

void describe_pipeline(const UoshTokens &tokens, const Stage *stages, int count, char *output, size_t capacity)
{
    output[0] = '\0';
    for (int i = 0; i < count; i++) {
        if (i)
            append_description(output, capacity, "|");
        for (size_t n = stages[i].first; n < stages[i].last; n++) {
            const UoshToken &token = tokens.items[n];
            if (token.kind == UoshTokenKind::Word) {
                append_description(output, capacity, token.text);
            } else if (token.kind == UoshTokenKind::Redirect || token.kind == UoshTokenKind::RedirectDup) {
                char operation[16];
                const bool input = token.fd == 0;
                snprintf(operation, sizeof(operation), "%d%s%s", token.fd, input ? "<" : ">",
                         token.kind == UoshTokenKind::RedirectDup ? "&"
                         : token.append                           ? ">"
                                                                  : "");
                append_description(output, capacity, operation);
                if (token.kind == UoshTokenKind::RedirectDup) {
                    char target[16];
                    snprintf(target, sizeof(target), "%d", token.target_fd);
                    append_description(output, capacity, target);
                }
            }
        }
    }
}

struct SavedEnv
{
    char *name;
    char *value;
    bool present;
};

void free_saved_env(SavedEnv *saved, int count)
{
    for (int i = 0; i < count; i++) {
        free(saved[i].name);
        free(saved[i].value);
    }
    free(saved);
}

bool save_assignments(const SimpleCommand &command, int count, SavedEnv **out)
{
    *out = nullptr;
    if (!count)
        return true;
    SavedEnv *saved = static_cast<SavedEnv *>(calloc((size_t)count, sizeof(SavedEnv)));
    if (!saved)
        return false;
    for (int i = 0; i < count; i++) {
        char *equals = strchr(command.words.items[i], '=');
        *equals = '\0';
        saved[i].name = duplicate_text(command.words.items[i]);
        const char *value = saved[i].name ? getenv(saved[i].name) : nullptr;
        saved[i].present = value != nullptr;
        if (saved[i].present)
            saved[i].value = duplicate_text(value);
        *equals = '=';
        if (!saved[i].name || (saved[i].present && !saved[i].value)) {
            free_saved_env(saved, count);
            return false;
        }
    }
    *out = saved;
    return true;
}

int restore_assignments(SavedEnv *saved, int count)
{
    int result = 0;
    for (int i = count - 1; i >= 0; i--) {
        const int status = saved[i].present ? setenv(saved[i].name, saved[i].value, 1) : unsetenv(saved[i].name);
        if (status != 0)
            result = 1;
    }
    return result;
}

bool persistent_assignment_builtin(UoshBuiltin builtin)
{
    if (!builtin)
        return true;
    static const char *const names[] = {":", ".", "exec", "exit", "export", "return", "set", "source", "unset"};
    for (const char *name : names) {
        if (builtin == uosh_find_builtin(name))
            return true;
    }
    return false;
}

int run_builtin_in_parent(SimpleCommand &command, UoshBuiltin builtin, int index)
{
    const bool persistent = persistent_assignment_builtin(builtin);
    SavedEnv *saved_env = nullptr;
    if (!persistent && !save_assignments(command, index, &saved_env))
        return 1;

    int status = apply_assignments(command, index);
    fflush(NULL);
    SavedFd saved[3];
    int saved_count = 0;
    if (status == 0 && !apply_redirections(command, saved, saved_count)) {
        restore_descriptors(saved, saved_count);
        saved_count = 0;
        status = 1;
    }
    if (status == 0)
        status = builtin ? builtin(command.words.count - index, command.words.items + index) : 0;
    fflush(NULL);
    const bool permanent_exec = status == 0 && builtin == uosh_find_builtin("exec") && command.words.count - index == 1;
    if (!permanent_exec)
        restore_descriptors(saved, saved_count);
    if (!persistent) {
        if (restore_assignments(saved_env, index) != 0 && status == 0)
            status = 1;
        free_saved_env(saved_env, index);
    }
    return status;
}

void drain_exec_handoff(int fd)
{
    char buffer[16];
    for (;;) {
        const ssize_t got = read(fd, buffer, sizeof(buffer));
        if (got > 0)
            continue;
        if (got < 0 && errno == EINTR)
            continue;
        break;
    }
    close(fd);
}

int run_pipeline(const UoshTokens &tokens, const Stage *stages, int stage_count, bool background, bool negate)
{
    SimpleCommand commands[kMaxStages] = {};
    for (int i = 0; i < stage_count; i++) {
        if (!prepare_command(tokens, stages[i], commands[i])) {
            for (int n = 0; n <= i; n++)
                command_free(commands[n]);
            return 2;
        }
    }

    char description[512];
    describe_pipeline(tokens, stages, stage_count, description, sizeof(description));
    if (stage_count == 1 && !background) {
        const int index = command_index(commands[0].words);
        if (index < commands[0].words.count && !commands[0].words.items) {
            command_free(commands[0]);
            return 1;
        }
        UoshBuiltin builtin =
            index < commands[0].words.count ? uosh_find_builtin(commands[0].words.items[index]) : nullptr;
        if (builtin || index == commands[0].words.count) {
            const int status = run_builtin_in_parent(commands[0], builtin, index);
            command_free(commands[0]);
            g_uosh_last_status = negate ? !status : status;
            return g_uosh_last_status;
        }
    }

    int pipes[kMaxStages - 1][2];
    for (int i = 0; i < stage_count - 1; i++) {
        pipes[i][0] = pipes[i][1] = -1;
        if (pipe(pipes[i]) != 0) {
            fprintf(stderr, "uosh: pipe: %s\n", strerror(errno));
            for (int n = 0; n < i; n++) {
                close(pipes[n][0]);
                close(pipes[n][1]);
            }
            for (int n = 0; n < stage_count; n++)
                command_free(commands[n]);
            return 1;
        }
    }

    int handoff[2] = {-1, -1};
    if (pipe(handoff) != 0 || fcntl(handoff[1], F_SETFD, FD_CLOEXEC) != 0) {
        const int error = errno;
        if (handoff[0] >= 0) {
            close(handoff[0]);
            close(handoff[1]);
        }
        for (int i = 0; i < stage_count - 1; i++) {
            close(pipes[i][0]);
            close(pipes[i][1]);
        }
        for (int i = 0; i < stage_count; i++)
            command_free(commands[i]);
        errno = error;
        fprintf(stderr, "uosh: pipe: %s\n", strerror(errno));
        return 1;
    }

    pid_t pids[kMaxStages];
    int created = 0;
    int fork_error = 0;
    pid_t pgid = 0;
    for (int i = 0; i < stage_count; i++) {
        const pid_t pid = fork();
        if (pid == 0) {
            close(handoff[0]);
            (void)setpgid(0, pgid ? pgid : 0);
            restore_child_signals();
            if (i > 0)
                (void)dup2(pipes[i - 1][0], 0);
            if (i + 1 < stage_count)
                (void)dup2(pipes[i][1], 1);
            for (int n = 0; n < stage_count - 1; n++) {
                close(pipes[n][0]);
                close(pipes[n][1]);
            }

            SimpleCommand &command = commands[i];
            const int index = command_index(command.words);
            if (apply_assignments(command, index) != 0)
                _exit(1);
            int no_saved = 0;
            if (!apply_redirections(command, nullptr, no_saved))
                _exit(1);
            if (index == command.words.count || !command.words.items)
                _exit(index == command.words.count ? 0 : 2);
            UoshBuiltin builtin = uosh_find_builtin(command.words.items[index]);
            if (builtin) {
                // Background builtins use job-owned storage, so the parent
                // need not wait for the builtin to finish before continuing.
                if (background)
                    close(handoff[1]);
                const int status = builtin(command.words.count - index, command.words.items + index);
                close(handoff[1]);
                _exit(status);
            }
            execvp(command.words.items[index], command.words.items + index);
            const int error = errno;
            fprintf(stderr, "uosh: %s: %s\n", command.words.items[index], strerror(error));
            close(handoff[1]);
            _exit(error == ENOENT ? 127 : 126);
        }
        if (pid < 0) {
            fork_error = errno;
            break;
        }
        if (!pgid)
            pgid = pid;
        (void)setpgid(pid, pgid);
        pids[created++] = pid;
    }

    close(handoff[1]);
    for (int i = 0; i < stage_count - 1; i++) {
        close(pipes[i][0]);
        close(pipes[i][1]);
    }
    if (created != stage_count) {
        if (pgid)
            (void)kill(-pgid, SIGKILL);
        for (int i = 0; i < created; i++) {
            int status;
            while (waitpid(pids[i], &status, 0) < 0 && errno == EINTR) {
            }
        }
        drain_exec_handoff(handoff[0]);
        for (int i = 0; i < stage_count; i++)
            command_free(commands[i]);
        fprintf(stderr, "uosh: fork: %s\n", strerror(fork_error));
        return 1;
    }

    drain_exec_handoff(handoff[0]);
    if (background) {
        CommandStorage *storage = static_cast<CommandStorage *>(malloc(sizeof(CommandStorage)));
        if (!storage) {
            fprintf(stderr, "uosh: out of memory\n");
            (void)kill(-pgid, SIGKILL);
            for (int i = 0; i < created; i++) {
                int status;
                while (waitpid(pids[i], &status, 0) < 0 && errno == EINTR) {
                }
            }
            for (int i = 0; i < stage_count; i++)
                command_free(commands[i]);
            return 1;
        }
        storage->count = stage_count;
        for (int i = 0; i < stage_count; i++) {
            storage->commands[i] = commands[i];
            commands[i] = {};
        }
        (void)uosh_job_track(description, pids, stage_count, pgid, true, command_storage_cleanup, storage);
    } else {
        (void)uosh_job_track(description, pids, stage_count, pgid, false);
        for (int i = 0; i < stage_count; i++)
            command_free(commands[i]);
    }
    if (negate && !background)
        g_uosh_last_status = !g_uosh_last_status;
    return g_uosh_last_status;
}

bool list_separator(UoshTokenKind kind)
{
    return kind == UoshTokenKind::Semicolon || kind == UoshTokenKind::Newline || kind == UoshTokenKind::AndIf ||
           kind == UoshTokenKind::OrIf || kind == UoshTokenKind::Background;
}

int execute_list(const UoshTokens &tokens, size_t *position, const char *const *stops, int stop_count, bool run);

int execute_pipeline(const UoshTokens &tokens, size_t *position, bool run)
{
    bool negate = false;
    while (*position < tokens.count && uosh_token_is(tokens.items[*position], "!")) {
        negate = !negate;
        (*position)++;
    }

    Stage stages[kMaxStages];
    int stage_count = 0;
    while (*position < tokens.count) {
        if (stage_count == kMaxStages) {
            fprintf(stderr, "uosh: pipeline has too many stages\n");
            return 2;
        }
        Stage &stage = stages[stage_count];
        stage.first = *position;
        while (*position < tokens.count && !list_separator(tokens.items[*position].kind) &&
               tokens.items[*position].kind != UoshTokenKind::Pipe)
            (*position)++;
        stage.last = *position;
        if (stage.first == stage.last) {
            fprintf(stderr, "uosh: empty pipeline stage\n");
            return 2;
        }
        stage_count++;
        if (*position >= tokens.count || tokens.items[*position].kind != UoshTokenKind::Pipe)
            break;
        (*position)++;
    }
    if (!run)
        return g_uosh_last_status;
    const bool background = *position < tokens.count && tokens.items[*position].kind == UoshTokenKind::Background;
    const int status = run_pipeline(tokens, stages, stage_count, background, negate);
    if (status == 2 && stage_count == kMaxStages)
        *position = tokens.count;
    return status;
}

bool at_stop(const UoshTokens &tokens, size_t position, const char *const *stops, int stop_count)
{
    for (int i = 0; i < stop_count; i++) {
        if (uosh_token_is(tokens.items[position], stops[i]))
            return true;
    }
    return false;
}

bool unexpected_keyword(const UoshToken &token)
{
    static const char *const keywords[] = {"then", "elif", "else", "fi", "do", "done"};
    for (const char *keyword : keywords) {
        if (uosh_token_is(token, keyword))
            return true;
    }
    return false;
}

int syntax_error(const UoshTokens &tokens, size_t *position, const char *message)
{
    fprintf(stderr, "uosh: syntax error: %s\n", message);
    *position = tokens.count;
    return 2;
}

int execute_if(const UoshTokens &tokens, size_t *position, bool run)
{
    (*position)++;
    bool chosen = false;
    int result = 0;
    static const char *const then_stop[] = {"then"};
    static const char *const body_stops[] = {"elif", "else", "fi"};
    static const char *const fi_stop[] = {"fi"};

    for (;;) {
        const int condition = execute_list(tokens, position, then_stop, 1, run && !chosen);
        if (g_uosh_exit_requested || g_uosh_return_requested)
            return condition;
        if (*position >= tokens.count || !uosh_token_is(tokens.items[*position], "then"))
            return syntax_error(tokens, position, "if needs then");
        (*position)++;
        const bool body_run = run && !chosen && condition == 0;
        const int body_status = execute_list(tokens, position, body_stops, 3, body_run);
        if (body_run) {
            result = body_status;
            chosen = true;
        }
        if (g_uosh_exit_requested || g_uosh_return_requested)
            return result;
        if (*position >= tokens.count)
            return syntax_error(tokens, position, "if needs fi");
        if (uosh_token_is(tokens.items[*position], "elif")) {
            (*position)++;
            continue;
        }
        if (uosh_token_is(tokens.items[*position], "else")) {
            (*position)++;
            const bool else_run = run && !chosen;
            const int else_status = execute_list(tokens, position, fi_stop, 1, else_run);
            if (else_run)
                result = else_status;
        }
        if (g_uosh_exit_requested || g_uosh_return_requested)
            return result;
        if (*position >= tokens.count || !uosh_token_is(tokens.items[*position], "fi"))
            return syntax_error(tokens, position, "if needs fi");
        (*position)++;
        return result;
    }
}

int execute_while(const UoshTokens &tokens, size_t *position, bool run)
{
    const size_t condition_start = ++(*position);
    int result = 0;
    static const char *const do_stop[] = {"do"};
    static const char *const done_stop[] = {"done"};
    for (;;) {
        *position = condition_start;
        const int condition = execute_list(tokens, position, do_stop, 1, run);
        if (g_uosh_exit_requested || g_uosh_return_requested)
            return condition;
        if (*position >= tokens.count || !uosh_token_is(tokens.items[*position], "do"))
            return syntax_error(tokens, position, "while needs do");
        (*position)++;
        if (!run || condition != 0 || g_uosh_exit_requested || g_uosh_return_requested) {
            (void)execute_list(tokens, position, done_stop, 1, false);
            if (*position >= tokens.count || !uosh_token_is(tokens.items[*position], "done"))
                return syntax_error(tokens, position, "while needs done");
            (*position)++;
            return result;
        }
        result = execute_list(tokens, position, done_stop, 1, true);
        if (g_uosh_exit_requested || g_uosh_return_requested)
            return result;
        if (*position >= tokens.count || !uosh_token_is(tokens.items[*position], "done"))
            return syntax_error(tokens, position, "while needs done");
        (*position)++;
        if (g_uosh_exit_requested || g_uosh_return_requested)
            return result;
    }
}

bool loop_variable_name(const char *name)
{
    if (!name || (!isalpha((unsigned char)*name) && *name != '_'))
        return false;
    for (name++; *name; name++) {
        if (!isalnum((unsigned char)*name) && *name != '_')
            return false;
    }
    return true;
}

int execute_for(const UoshTokens &tokens, size_t *position, bool run)
{
    (*position)++;
    if (*position >= tokens.count || tokens.items[*position].kind != UoshTokenKind::Word ||
        !loop_variable_name(tokens.items[*position].text))
        return syntax_error(tokens, position, "for needs a variable name");
    const char *name = tokens.items[*position].text;
    (*position)++;

    WordList values = {};
    if (*position < tokens.count && uosh_token_is(tokens.items[*position], "in")) {
        (*position)++;
        while (*position < tokens.count && !list_separator(tokens.items[*position].kind)) {
            if (tokens.items[*position].kind != UoshTokenKind::Word) {
                words_free(values);
                return syntax_error(tokens, position, "invalid for value list");
            }
            if (!append_expanded_words(values, tokens.items[*position].text)) {
                words_free(values);
                return syntax_error(tokens, position, "could not expand for values");
            }
            (*position)++;
        }
    } else {
        for (int i = 1; i < g_uosh_argc; i++) {
            char *value = duplicate_text(g_uosh_argv[i]);
            if (!value || !word_push(values, value)) {
                free(value);
                words_free(values);
                return syntax_error(tokens, position, "out of memory");
            }
        }
    }

    while (*position < tokens.count && (tokens.items[*position].kind == UoshTokenKind::Semicolon ||
                                        tokens.items[*position].kind == UoshTokenKind::Newline))
        (*position)++;
    if (*position >= tokens.count || !uosh_token_is(tokens.items[*position], "do")) {
        words_free(values);
        return syntax_error(tokens, position, "for needs do");
    }
    (*position)++;
    const size_t body_start = *position;
    static const char *const done_stop[] = {"done"};
    int result = 0;
    if (!run || values.count == 0) {
        (void)execute_list(tokens, position, done_stop, 1, false);
    } else {
        for (int i = 0; i < values.count; i++) {
            if (setenv(name, values.items[i], 1) != 0) {
                words_free(values);
                return syntax_error(tokens, position, "could not set loop variable");
            }
            *position = body_start;
            result = execute_list(tokens, position, done_stop, 1, true);
            if (g_uosh_exit_requested || g_uosh_return_requested) {
                words_free(values);
                return result;
            }
            if (*position >= tokens.count || !uosh_token_is(tokens.items[*position], "done")) {
                words_free(values);
                return syntax_error(tokens, position, "for needs done");
            }
        }
    }
    words_free(values);
    if (*position >= tokens.count || !uosh_token_is(tokens.items[*position], "done"))
        return syntax_error(tokens, position, "for needs done");
    (*position)++;
    return result;
}

int execute_list(const UoshTokens &tokens, size_t *position, const char *const *stops, int stop_count, bool run)
{
    int status = g_uosh_last_status;
    bool condition = true;
    while (*position < tokens.count) {
        while (*position < tokens.count && (tokens.items[*position].kind == UoshTokenKind::Semicolon ||
                                            tokens.items[*position].kind == UoshTokenKind::Newline))
            (*position)++;
        if (*position >= tokens.count || at_stop(tokens, *position, stops, stop_count))
            break;
        if (unexpected_keyword(tokens.items[*position]))
            return syntax_error(tokens, position, "unexpected compound-command keyword");

        const bool command_run = run && condition;
        const int previous_status = status;
        if (uosh_token_is(tokens.items[*position], "if")) {
            const int result = execute_if(tokens, position, command_run);
            status = command_run ? result : previous_status;
        } else if (uosh_token_is(tokens.items[*position], "while")) {
            const int result = execute_while(tokens, position, command_run);
            status = command_run ? result : previous_status;
        } else if (uosh_token_is(tokens.items[*position], "for")) {
            const int result = execute_for(tokens, position, command_run);
            status = command_run ? result : previous_status;
        } else {
            status = execute_pipeline(tokens, position, command_run);
        }
        g_uosh_last_status = status;
        if (*position >= tokens.count || g_uosh_exit_requested || g_uosh_return_requested)
            break;

        const UoshTokenKind separator = tokens.items[*position].kind;
        if (separator == UoshTokenKind::AndIf) {
            condition = status == 0;
            (*position)++;
        } else if (separator == UoshTokenKind::OrIf) {
            condition = status != 0;
            (*position)++;
        } else if (separator == UoshTokenKind::Background) {
            condition = true;
            (*position)++;
        } else if (separator == UoshTokenKind::Semicolon || separator == UoshTokenKind::Newline) {
            condition = true;
        } else {
            return syntax_error(tokens, position, "expected a command separator");
        }
    }
    g_uosh_last_status = status;
    return status;
}

} // namespace

int uosh_execute_program(const char *input)
{
    UoshTokens tokens;
    char error[128];
    if (!uosh_lex(input, &tokens, error, sizeof(error))) {
        fprintf(stderr, "uosh: %s\n", error);
        g_uosh_last_status = 2;
        return 2;
    }
    size_t position = 0;
    const int status = execute_list(tokens, &position, nullptr, 0, true);
    uosh_tokens_free(&tokens);
    g_uosh_last_status = status;
    return status;
}
