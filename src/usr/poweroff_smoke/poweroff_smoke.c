#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <signal.h>
#include <stdint.h>
#include <syscall.h>
#include <uapi/syscalls.h>
#include <unistd.h>

#define SCOPE "poweroff-smoke"

int main(void)
{
    static const char payload[] = "poweroff sync payload\n";
    const int fd = open("/data/poweroff-smoke.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, payload, sizeof(payload) - 1) != (ssize_t)(sizeof(payload) - 1)) {
        LOG_ERROR(SCOPE, "could not prepare writeback payload, errno %d", errno);
        if (fd >= 0)
            close(fd);
        return 1;
    }

    pid_t children[4];
    unsigned created = 0;
    for (; created < 4; created++) {
        const pid_t pid = fork();
        if (pid == 0) {
            for (;;) {
                for (volatile unsigned i = 0; i < 10000; i++) {
                }
                sleep_ms(1);
            }
        }
        if (pid < 0) {
            LOG_ERROR(SCOPE, "fork %u failed, errno %d", created, errno);
            for (unsigned i = 0; i < created; i++)
                kill(children[i], SIGKILL);
            close(fd);
            return 1;
        }
        children[created] = pid;
    }

    // Let the workers occupy a mixture of running, ready, and sleeping states.
    // The payload descriptor stays open so shutdown must still sync correctly.
    sleep_ms(50);
    LOG_INFO(SCOPE, "%s", "poweroff smoke: requesting");
    syscall0(SYS_POWEROFF);

    LOG_ERROR(SCOPE, "%s", "SYS_POWEROFF unexpectedly returned");
    for (unsigned i = 0; i < created; i++)
        kill(children[i], SIGKILL);
    close(fd);
    return 1;
}
