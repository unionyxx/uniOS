#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-ai] [file ...]";

// A file that failed to open is marked with a negative descriptor, and one
// that fails while writing is closed and marked the same way: tee reports the
// error once and keeps copying to everything else.
COREUTIL_COMMAND(tee)
{
    bool append = false;
    int option;
    while ((option = cu_getopt(argc, argv, "ai", synopsis)) != -1) {
        if (option == 'a')
            append = true;
        else
            signal(SIGINT, SIG_IGN);
    }

    const int count = argc - optind;
    int *fds = cu_alloc(sizeof(int) * (size_t)(count > 0 ? count : 1));
    int status = 0;
    for (int i = 0; i < count; i++) {
        fds[i] = open(argv[optind + i], O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0666);
        if (fds[i] < 0) {
            cu_fail(argv[optind + i]);
            status = 1;
        }
    }

    uint8_t *buffer = cu_alloc(CU_IO_BYTES);
    for (;;) {
        const ssize_t got = read(STDIN_FILENO, buffer, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            cu_fail("stdin");
            status = 1;
            break;
        }
        if (got == 0)
            break;
        if (cu_write_all(STDOUT_FILENO, buffer, (size_t)got) != CU_COPY_OK) {
            cu_fail("stdout");
            status = 1;
        }
        for (int i = 0; i < count; i++) {
            if (fds[i] < 0)
                continue;
            if (cu_write_all(fds[i], buffer, (size_t)got) != CU_COPY_OK) {
                cu_fail(argv[optind + i]);
                if (close(fds[i]) != 0)
                    cu_fail(argv[optind + i]);
                fds[i] = -1;
                status = 1;
            }
        }
    }

    for (int i = 0; i < count; i++) {
        if (fds[i] >= 0 && close(fds[i]) != 0) {
            cu_fail(argv[optind + i]);
            status = 1;
        }
    }
    free(buffer);
    free(fds);
    return status;
}
