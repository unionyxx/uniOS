#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "uosh.h"

int g_uosh_last_status;
int g_uosh_argc = 1;
char **g_uosh_argv;
int g_uosh_source_depth;
bool g_uosh_interactive;
bool g_uosh_exit_requested;
bool g_uosh_return_requested;
volatile sig_atomic_t g_uosh_sigint_pending;

namespace {

void sigint_handler(int)
{
    g_uosh_sigint_pending = 1;
}

void usage()
{
    printf("usage: uosh [-i] [-c command [name [argument ...]]] [script [argument ...]]\n"
           "       uosh --help\n"
           "       uosh --version\n");
}

void initialize_process_state(bool home)
{
    if (!getenv("PATH"))
        (void)setenv("PATH", "/bin:/usr/bin", 0);
    if (!getenv("SHELL"))
        (void)setenv("SHELL", "/bin/uosh", 0);
    if (home) {
        const char *home_path = getenv("HOME");
        if (home_path && *home_path && chdir(home_path) != 0 && chdir("/Users/root") != 0)
            (void)chdir("/");
    }
    const char *logical = getenv("PWD");
    char cwd[PATH_MAX];
    if (!logical || logical[0] != '/') {
        if (getcwd(cwd, sizeof(cwd)))
            (void)setenv("PWD", cwd, 1);
    }
}

void install_shell_signals()
{
    struct sigaction ignore = {};
    ignore.sa_handler = SIG_IGN;
    (void)sigaction(SIGTSTP, &ignore, nullptr);
    (void)sigaction(SIGTTIN, &ignore, nullptr);
    (void)sigaction(SIGTTOU, &ignore, nullptr);

    struct sigaction action = {};
    action.sa_handler = sigint_handler;
    (void)sigaction(SIGINT, &action, nullptr);
}

int interactive_loop()
{
    char line[4096];
    while (!g_uosh_exit_requested) {
        uosh_job_reap();
        uosh_print_prompt();
        if (!uosh_read_interactive(line, sizeof(line)))
            break;
        if (line[0])
            (void)uosh_execute_program(line);
    }
    return g_uosh_last_status;
}

char *read_descriptor(int fd)
{
    struct stat st;
    size_t capacity = 4096;
    if (fstat(fd, &st) == 0 && st.st_size >= 0 && (uint64_t)st.st_size < SIZE_MAX - 1)
        capacity = (size_t)st.st_size + 1;
    if (capacity < 2)
        capacity = 2;
    char *data = static_cast<char *>(malloc(capacity));
    if (!data) {
        errno = ENOMEM;
        return nullptr;
    }

    size_t length = 0;
    for (;;) {
        if (length + 1 == capacity) {
            if (capacity > SIZE_MAX / 2) {
                free(data);
                errno = EFBIG;
                return nullptr;
            }
            capacity *= 2;
            void *memory = realloc(data, capacity);
            if (!memory) {
                free(data);
                errno = ENOMEM;
                return nullptr;
            }
            data = static_cast<char *>(memory);
        }
        const ssize_t got = read(fd, data + length, capacity - length - 1);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            const int error = errno;
            free(data);
            errno = error;
            return nullptr;
        }
        if (got == 0)
            break;
        length += (size_t)got;
    }
    data[length] = '\0';
    return data;
}

} // namespace

char *uosh_read_file(const char *path)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return nullptr;
    char *program = read_descriptor(fd);
    const int error = errno;
    close(fd);
    errno = error;
    return program;
}

extern "C" int main(int argc, char **argv)
{
    g_uosh_argv = argv;
    bool force_interactive = false;
    bool command_selected = false;
    const char *command = nullptr;
    const char *script = nullptr;
    int index = 1;
    while (index < argc) {
        const char *option = argv[index];
        if (strcmp(option, "--help") == 0) {
            usage();
            printf("\nuosh executes native commands through PATH and supports interactive and script input.\n");
            return 0;
        }
        if (strcmp(option, "--version") == 0) {
            printf("uosh (uniOS) 1.0\n");
            return 0;
        }
        if (strcmp(option, "--") == 0) {
            index++;
            break;
        }
        if (option[0] != '-' || option[1] == '\0')
            break;
        if (option[1] == '-') {
            fprintf(stderr, "uosh: unknown option: %s\n", option);
            return 2;
        }
        bool command_option = false;
        for (size_t n = 1; option[n]; n++) {
            if (option[n] == 'i')
                force_interactive = true;
            else if (option[n] == 'c')
                command_option = true;
            else {
                fprintf(stderr, "uosh: unknown option: -%c\n", option[n]);
                return 2;
            }
        }
        if (command_option) {
            if (index + 1 >= argc) {
                fprintf(stderr, "uosh: -c needs a command\n");
                return 2;
            }
            command = argv[index + 1];
            index += 2;
            command_selected = true;
            break;
        }
        index++;
    }

    char *local_argv[] = {argv[0], nullptr};
    if (command_selected) {
        if (index < argc) {
            g_uosh_argc = argc - index;
            g_uosh_argv = argv + index;
        } else {
            g_uosh_argc = 1;
            g_uosh_argv = local_argv;
        }
    } else if (index < argc) {
        script = argv[index];
        g_uosh_argc = argc - index;
        g_uosh_argv = argv + index;
    } else {
        g_uosh_argc = 1;
        g_uosh_argv = argv;
    }

    g_uosh_interactive = force_interactive || (!command && !script && isatty(0));
    initialize_process_state(g_uosh_interactive && !command && !script);
    install_shell_signals();

    if (g_uosh_interactive && access("/etc/uosh.rc", F_OK) == 0)
        (void)uosh_execute_program("source /etc/uosh.rc");

    if (command) {
        (void)uosh_execute_program(command);
    } else if (script) {
        char *program = uosh_read_file(script);
        if (!program) {
            fprintf(stderr, "uosh: %s: %s\n", script, strerror(errno));
            return 1;
        }
        (void)uosh_execute_program(program);
        free(program);
    } else if (!g_uosh_interactive) {
        char *program = read_descriptor(0);
        if (!program) {
            fprintf(stderr, "uosh: stdin: %s\n", strerror(errno));
            return 1;
        }
        (void)uosh_execute_program(program);
        free(program);
    }

    if (g_uosh_interactive && !g_uosh_exit_requested)
        return interactive_loop();
    return g_uosh_last_status;
}
