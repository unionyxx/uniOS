#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-0prt] [-d delim | -E eof] [-I replace | -L lines | -n max] [utility [argument ...]]";

typedef struct
{
    int delimiter; // -1: blanks and quotes; otherwise an exact byte delimiter
    const char *eof;
    const char *replace;
    size_t max_arguments;
    size_t max_lines;
    bool trace;
    bool prompt;
    bool no_run;
} Options;

typedef struct
{
    const Options *options;
    char **base;
    size_t base_count;
    char **items;
    size_t count;
    size_t capacity;
    size_t lines;
    int status;
    bool fatal;
    bool ran;
} Runner;

typedef enum
{
    RUN_OK,
    RUN_FATAL,
    RUN_TOO_LARGE
} RunResult;

static bool safe_byte(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           strchr("_+-./:=,%@", c) != NULL;
}

static void trace_argument(CuBuf *output, const char *argument)
{
    bool safe = *argument != '\0';
    for (const unsigned char *p = (const unsigned char *)argument; *p; p++) {
        if (!safe_byte(*p)) {
            safe = false;
            break;
        }
    }
    if (safe) {
        cu_buf_puts(output, argument);
        return;
    }
    cu_buf_putc(output, '\'');
    for (const char *p = argument; *p; p++) {
        if (*p == '\'')
            cu_buf_puts(output, "'\\''");
        else
            cu_buf_putc(output, (unsigned char)*p);
    }
    cu_buf_putc(output, '\'');
}

static bool print_command(char *const arguments[], bool prompt)
{
    CuBuf output = {0};
    for (size_t i = 0; arguments[i]; i++) {
        if (i)
            cu_buf_putc(&output, ' ');
        trace_argument(&output, arguments[i]);
    }
    cu_buf_puts(&output, prompt ? "?..." : "\n");
    const bool ok = cu_write_all(STDERR_FILENO, output.data, output.size) == CU_COPY_OK;
    free(output.data);
    return ok;
}

static int confirm_command(void)
{
    const int tty = open("/dev/tty", O_RDONLY);
    if (tty < 0) {
        cu_fail("/dev/tty");
        return -1;
    }
    char answer = '\0';
    ssize_t got;
    do {
        got = read(tty, &answer, 1);
    } while (got < 0 && errno == EINTR);
    if (got <= 0) {
        if (got == 0)
            errno = EIO;
        cu_fail("/dev/tty");
        close(tty);
        return -1;
    }
    char scratch[64];
    bool newline = answer == '\n';
    while (!newline) {
        got = read(tty, scratch, sizeof(scratch));
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            break;
        for (ssize_t i = 0; i < got; i++) {
            if (scratch[i] == '\n') {
                newline = true;
                break;
            }
        }
    }
    close(tty);
    return answer == 'y' || answer == 'Y' ? 1 : 0;
}

// The close-on-exec error pipe distinguishes a utility's own 126/127 exit
// status from execvp failing before any utility code ran.
static RunResult invoke(Runner *runner, char *const arguments[])
{
    if (runner->options->trace || runner->options->prompt) {
        if (!print_command(arguments, runner->options->prompt)) {
            cu_fail("stderr");
            runner->status = 125;
            runner->fatal = true;
            return RUN_FATAL;
        }
    }
    if (runner->options->prompt) {
        const int confirmed = confirm_command();
        if (confirmed < 0) {
            runner->status = 125;
            runner->fatal = true;
            return RUN_FATAL;
        }
        if (confirmed == 0)
            return RUN_OK;
    }

    int errors[2];
    if (pipe(errors) != 0) {
        cu_fail("pipe");
        runner->status = 125;
        runner->fatal = true;
        return RUN_FATAL;
    }
    const pid_t child = fork();
    if (child == 0) {
        close(errors[0]);
        if (fcntl(errors[1], F_SETFD, FD_CLOEXEC) != 0) {
            const int saved = errno;
            (void)write(errors[1], &saved, sizeof(saved));
            _exit(126);
        }
        execvp(arguments[0], arguments);
        const int saved = errno;
        (void)write(errors[1], &saved, sizeof(saved));
        _exit(saved == ENOENT ? 127 : 126);
    }
    if (child < 0) {
        const int saved = errno;
        close(errors[0]);
        close(errors[1]);
        errno = saved;
        cu_fail("fork");
        runner->status = 125;
        runner->fatal = true;
        return RUN_FATAL;
    }
    close(errors[1]);
    int exec_error = 0;
    ssize_t got;
    do {
        got = read(errors[0], &exec_error, sizeof(exec_error));
    } while (got < 0 && errno == EINTR);
    close(errors[0]);
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child) {
        cu_fail("waitpid");
        runner->status = 125;
        runner->fatal = true;
        return RUN_FATAL;
    }
    if (got == (ssize_t)sizeof(exec_error)) {
        if (exec_error == E2BIG)
            return RUN_TOO_LARGE;
        errno = exec_error;
        cu_fail(arguments[0]);
        runner->status = exec_error == ENOENT ? 127 : 126;
        runner->fatal = true;
        return RUN_FATAL;
    }
    if (WIFSIGNALED(status)) {
        cu_error("%s: terminated by signal %d", arguments[0], WTERMSIG(status));
        runner->status = 125;
        runner->fatal = true;
        return RUN_FATAL;
    }
    if (!WIFEXITED(status)) {
        runner->status = 125;
        runner->fatal = true;
        return RUN_FATAL;
    }
    const int code = WEXITSTATUS(status);
    if (code == 0)
        return RUN_OK;
    if (code == 255) {
        cu_error("%s: exited with status 255; aborting", arguments[0]);
        runner->status = 124;
        runner->fatal = true;
        return RUN_FATAL;
    }
    if (runner->status == 0)
        runner->status = 123;
    return RUN_OK;
}

static char **normal_arguments(Runner *runner, char **items, size_t count)
{
    const size_t total = runner->base_count + count;
    char **arguments = cu_alloc((total + 1) * sizeof(*arguments));
    size_t at = 0;
    for (size_t i = 0; i < runner->base_count; i++)
        arguments[at++] = runner->base[i];
    for (size_t i = 0; i < count; i++)
        arguments[at++] = items[i];
    arguments[at] = NULL;
    return arguments;
}

static RunResult run_normal(Runner *runner, char **items, size_t count)
{
    char **arguments = normal_arguments(runner, items, count);
    runner->ran = true;
    RunResult result = invoke(runner, arguments);
    free(arguments);
    if (result != RUN_TOO_LARGE)
        return result;
    if (count < 2) {
        errno = E2BIG;
        cu_fail(runner->base[0]);
        runner->status = 126;
        runner->fatal = true;
        return RUN_FATAL;
    }

    // No arbitrary batch-size ceiling: if the native exec limit rejects a
    // large default batch, divide it until every individual argument fits.
    const size_t middle = count / 2;
    result = run_normal(runner, items, middle);
    if (result == RUN_FATAL)
        return result;
    return run_normal(runner, items + middle, count - middle);
}

static bool flush_items(Runner *runner)
{
    if (runner->count == 0)
        return !runner->fatal;
    (void)run_normal(runner, runner->items, runner->count);
    for (size_t i = 0; i < runner->count; i++)
        free(runner->items[i]);
    runner->count = 0;
    runner->lines = 0;
    return !runner->fatal;
}

static bool add_item(Runner *runner, char *item)
{
    if (runner->options->eof && runner->options->delimiter < 0 && strcmp(item, runner->options->eof) == 0) {
        free(item);
        return false;
    }
    if (runner->count == runner->capacity) {
        const size_t capacity = runner->capacity ? runner->capacity * 2 : 16;
        char **grown = realloc(runner->items, capacity * sizeof(*runner->items));
        if (!grown) {
            cu_error("out of memory");
            exit(1);
        }
        runner->items = grown;
        runner->capacity = capacity;
    }
    runner->items[runner->count++] = item;
    if (runner->count == runner->options->max_arguments)
        flush_items(runner);
    return true;
}

static char *replace_text(const char *original, const char *needle, const char *replacement)
{
    CuBuf result = {0};
    const size_t needle_length = strlen(needle);
    const size_t replacement_length = strlen(replacement);
    if (needle_length == 0) {
        cu_buf_puts(&result, original);
    } else {
        const char *position = original;
        for (;;) {
            const char *found = strstr(position, needle);
            if (!found) {
                cu_buf_puts(&result, position);
                break;
            }
            cu_buf_put(&result, position, (size_t)(found - position));
            cu_buf_put(&result, replacement, replacement_length);
            position = found + needle_length;
        }
    }
    cu_buf_putc(&result, '\0');
    return (char *)result.data;
}

static bool run_replacement(Runner *runner, const char *item)
{
    if (runner->options->eof && strcmp(item, runner->options->eof) == 0)
        return false;
    char **arguments = cu_alloc((runner->base_count + 1) * sizeof(*arguments));
    for (size_t i = 0; i < runner->base_count; i++)
        arguments[i] = replace_text(runner->base[i], runner->options->replace, item);
    arguments[runner->base_count] = NULL;
    runner->ran = true;
    const RunResult result = invoke(runner, arguments);
    if (result == RUN_TOO_LARGE) {
        errno = E2BIG;
        cu_fail(arguments[0]);
        runner->status = 126;
        runner->fatal = true;
    }
    for (size_t i = 0; i < runner->base_count; i++)
        free(arguments[i]);
    free(arguments);
    return !runner->fatal;
}

static bool blank(unsigned char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

typedef struct
{
    Runner *runner;
    CuBuf item;
    bool in_item;
    bool single_quote;
    bool double_quote;
    bool escaped;
    bool line_has_items;
    bool stop;
} Tokenizer;

static bool finish_token(Tokenizer *tokenizer)
{
    if (!tokenizer->in_item)
        return true;
    cu_buf_putc(&tokenizer->item, '\0');
    char *item = (char *)tokenizer->item.data;
    tokenizer->item.data = NULL;
    tokenizer->item.size = tokenizer->item.capacity = 0;
    tokenizer->in_item = false;
    tokenizer->line_has_items = true;
    if (!add_item(tokenizer->runner, item)) {
        tokenizer->stop = true;
        return false;
    }
    return !tokenizer->runner->fatal;
}

static bool end_line(Tokenizer *tokenizer)
{
    if (!tokenizer->line_has_items)
        return true;
    tokenizer->line_has_items = false;
    tokenizer->runner->lines++;
    if (tokenizer->runner->options->max_lines > 0 &&
        tokenizer->runner->lines == tokenizer->runner->options->max_lines) {
        flush_items(tokenizer->runner);
    }
    return !tokenizer->runner->fatal;
}

static bool token_byte(Tokenizer *tokenizer, unsigned char c)
{
    if (c == '\0') {
        cu_error("NUL byte in input without -0");
        tokenizer->runner->status = 1;
        tokenizer->runner->fatal = true;
        return false;
    }
    if (tokenizer->escaped) {
        cu_buf_putc(&tokenizer->item, c);
        tokenizer->escaped = false;
        tokenizer->in_item = true;
        return true;
    }
    if (tokenizer->single_quote) {
        if (c == '\'')
            tokenizer->single_quote = false;
        else
            cu_buf_putc(&tokenizer->item, c);
        return true;
    }
    if (tokenizer->double_quote) {
        if (c == '"')
            tokenizer->double_quote = false;
        else
            cu_buf_putc(&tokenizer->item, c);
        return true;
    }
    if (c == '\\') {
        tokenizer->escaped = true;
        tokenizer->in_item = true;
        return true;
    }
    if (c == '\'' || c == '"') {
        tokenizer->single_quote = c == '\'';
        tokenizer->double_quote = c == '"';
        tokenizer->in_item = true;
        return true;
    }
    if (blank(c)) {
        if (!finish_token(tokenizer))
            return false;
        return c != '\n' || end_line(tokenizer);
    }
    cu_buf_putc(&tokenizer->item, c);
    tokenizer->in_item = true;
    return true;
}

static bool finish_default(Tokenizer *tokenizer)
{
    if (tokenizer->escaped || tokenizer->single_quote || tokenizer->double_quote) {
        cu_error(tokenizer->escaped ? "trailing backslash" : "unmatched quote");
        tokenizer->runner->status = 1;
        tokenizer->runner->fatal = true;
        return false;
    }
    if (!finish_token(tokenizer))
        return false;
    return end_line(tokenizer);
}

static void read_default(Runner *runner)
{
    Tokenizer tokenizer = {.runner = runner};
    uint8_t *chunk = cu_alloc(CU_IO_BYTES);
    bool reading = true;
    while (reading && !runner->fatal && !tokenizer.stop) {
        const ssize_t got = read(STDIN_FILENO, chunk, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            cu_fail("stdin");
            runner->status = 1;
            runner->fatal = true;
            break;
        }
        if (got == 0)
            break;
        for (ssize_t i = 0; i < got; i++) {
            if (!token_byte(&tokenizer, chunk[i])) {
                reading = false;
                break;
            }
        }
    }
    if (!runner->fatal && !tokenizer.stop)
        (void)finish_default(&tokenizer);
    if (!runner->fatal && runner->count > 0)
        flush_items(runner);
    free(tokenizer.item.data);
    free(chunk);
}

static void read_delimited(Runner *runner)
{
    CuBuf item = {0};
    bool present = false;
    uint8_t *chunk = cu_alloc(CU_IO_BYTES);
    bool stop = false;
    while (!stop && !runner->fatal) {
        const ssize_t got = read(STDIN_FILENO, chunk, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            cu_fail("stdin");
            runner->status = 1;
            runner->fatal = true;
            break;
        }
        if (got == 0)
            break;
        for (ssize_t i = 0; i < got; i++) {
            const unsigned char c = chunk[i];
            if (c == (unsigned char)runner->options->delimiter) {
                cu_buf_putc(&item, '\0');
                if (!add_item(runner, (char *)item.data)) {
                    stop = true;
                    item.data = NULL;
                    break;
                }
                item.data = NULL;
                item.size = item.capacity = 0;
                present = false;
            } else {
                if (c == '\0') {
                    cu_error("NUL byte in input with this delimiter");
                    runner->status = 1;
                    runner->fatal = true;
                    break;
                }
                cu_buf_putc(&item, c);
                present = true;
            }
        }
    }
    if (!runner->fatal && !stop && present) {
        cu_buf_putc(&item, '\0');
        (void)add_item(runner, (char *)item.data);
        item.data = NULL;
    }
    if (!runner->fatal && runner->count > 0)
        flush_items(runner);
    free(item.data);
    free(chunk);
}

static bool replacement_line(Runner *runner, const CuBuf *raw)
{
    size_t start = 0;
    while (start < raw->size && (raw->data[start] == ' ' || raw->data[start] == '\t'))
        start++;
    if (start == raw->size)
        return true;
    CuBuf item = {0};
    bool single = false, double_quote = false, escaped = false;
    for (size_t i = start; i < raw->size; i++) {
        const unsigned char c = raw->data[i];
        if (c == '\0') {
            cu_error("NUL byte in input");
            free(item.data);
            runner->status = 1;
            runner->fatal = true;
            return false;
        }
        if (escaped) {
            cu_buf_putc(&item, c);
            escaped = false;
        } else if (single) {
            if (c == '\'')
                single = false;
            else
                cu_buf_putc(&item, c);
        } else if (double_quote) {
            if (c == '"')
                double_quote = false;
            else
                cu_buf_putc(&item, c);
        } else if (c == '\\') {
            escaped = true;
        } else if (c == '\'' || c == '"') {
            single = c == '\'';
            double_quote = c == '"';
        } else {
            cu_buf_putc(&item, c);
        }
    }
    if (escaped || single || double_quote) {
        cu_error(escaped ? "trailing backslash" : "unmatched quote");
        free(item.data);
        runner->status = 1;
        runner->fatal = true;
        return false;
    }
    cu_buf_putc(&item, '\0');
    const bool proceed = run_replacement(runner, (char *)item.data);
    free(item.data);
    return proceed;
}

static void read_replacements(Runner *runner)
{
    CuLines reader;
    cu_lines_init(&reader, STDIN_FILENO);
    CuBuf line = {0};
    bool newline;
    int result;
    while (!runner->fatal && (result = cu_lines_next(&reader, &line, &newline)) > 0) {
        if (!replacement_line(runner, &line))
            break;
    }
    if (result < 0) {
        cu_fail("stdin");
        runner->status = 1;
        runner->fatal = true;
    }
    free(line.data);
    cu_lines_destroy(&reader);
}

COREUTIL_COMMAND(xargs)
{
    Options options = {.delimiter = -1, .max_arguments = SIZE_MAX};
    int option;
    while ((option = cu_getopt(argc, argv, "0d:E:I:L:n:prt", synopsis)) != -1) {
        switch (option) {
            case '0':
                options.delimiter = 0;
                break;
            case 'd':
                if (optarg[0] == '\0' || optarg[1] != '\0') {
                    cu_error("delimiter must be one byte: %s", optarg);
                    return 2;
                }
                options.delimiter = (unsigned char)optarg[0];
                break;
            case 'E':
                options.eof = optarg;
                break;
            case 'I':
                options.replace = optarg;
                options.max_arguments = SIZE_MAX;
                options.max_lines = 0;
                break;
            case 'L':
                if (!cu_parse_u64(optarg, &options.max_lines) || options.max_lines == 0)
                    cu_bad_number("line count", optarg);
                options.replace = NULL;
                options.max_arguments = SIZE_MAX;
                break;
            case 'n':
                if (!cu_parse_u64(optarg, &options.max_arguments) || options.max_arguments == 0)
                    cu_bad_number("argument count", optarg);
                options.replace = NULL;
                options.max_lines = 0;
                break;
            case 'p':
                options.prompt = true;
                break;
            case 'r':
                options.no_run = true;
                break;
            case 't':
                options.trace = true;
                break;
            default:
                break;
        }
    }

    Runner runner = {.options = &options,
                     .base = optind < argc ? argv + optind : (char *[]){"echo", NULL},
                     .base_count = optind < argc ? (size_t)(argc - optind) : 1};
    if (options.replace)
        read_replacements(&runner);
    else if (options.delimiter >= 0)
        read_delimited(&runner);
    else
        read_default(&runner);

    if (!runner.fatal && !runner.ran && !options.no_run && !options.replace) {
        (void)run_normal(&runner, NULL, 0);
    }
    for (size_t i = 0; i < runner.count; i++)
        free(runner.items[i]);
    free(runner.items);
    return runner.status;
}
