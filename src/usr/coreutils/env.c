#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-i] [-u name] [name=value ...] [utility [argument ...]]";

extern char **environ;

// With no utility, prints the environment as it is after the options.
static int print_environment(void)
{
    CuBuf out = {NULL, 0, 0};
    for (char **entry = environ; entry && *entry; entry++) {
        cu_buf_puts(&out, *entry);
        cu_buf_putc(&out, '\n');
    }
    const bool ok = cu_write_all(STDOUT_FILENO, out.data, out.size) == CU_COPY_OK;
    free(out.data);
    if (!ok)
        cu_fail("stdout");
    return ok ? 0 : 1;
}

COREUTIL_COMMAND(env)
{
    bool clear = false;
    int option;
    while ((option = cu_getopt(argc, argv, "iu:", synopsis)) != -1) {
        if (option == 'i') {
            clear = true;
        } else {
            // A name that cannot be in the environment is not an error: it is
            // unset if it was there and otherwise ignored.
            if (unsetenv(optarg) != 0) {
                cu_fail(optarg);
                return 1;
            }
        }
    }

    // An empty environment means no entries at all; -i clears after -u.
    if (clear) {
        if (clearenv() != 0) {
            cu_error("clearenv failed");
            return 1;
        }
    }

    int status = 0;
    while (optind < argc) {
        const char *assignment = argv[optind];
        const char *equals = strchr(assignment, '=');
        if (!equals)
            break;
        if (equals == assignment) {
            cu_error("invalid name: %s", assignment);
            return 2;
        }
        char name[256];
        const size_t length = (size_t)(equals - assignment);
        if (length >= sizeof(name)) {
            cu_error("name too long: %s", assignment);
            return 2;
        }
        memcpy(name, assignment, length);
        name[length] = '\0';
        if (setenv(name, equals + 1, 1) != 0) {
            cu_fail(name);
            return 1;
        }
        optind++;
    }

    if (optind == argc)
        return print_environment();

    const pid_t child = fork();
    if (child == 0) {
        execvp(argv[optind], argv + optind);
        // execvp's error is the command's own failure, not env's.
        const int saved = errno;
        cu_fail(argv[optind]);
        _exit(saved == ENOENT ? 127 : 126);
    }
    if (child < 0) {
        cu_fail("fork");
        return 1;
    }

    int status_code = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status_code, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status_code))
        status = 125;
    else
        status = WEXITSTATUS(status_code);
    return status;
}
