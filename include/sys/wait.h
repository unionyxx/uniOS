#pragma once
#include <sys/types.h>
#include <uapi/syscalls.h>

#ifdef __cplusplus
extern "C" {
#endif

/* wait status: (exit code << 8) for a normal exit, the signal number for a
 * death by signal, 0x7f for a stopped child. */

#define WEXITSTATUS(status) (((status) & 0xff00) >> 8)
#define WTERMSIG(status) ((status) & 0x7f)
#define WSTOPSIG(status) (((status) & 0xff00) >> 8)
#define WIFEXITED(status) (((status) & 0x7f) == 0)
#define WIFSIGNALED(status) (((status) & 0x7f) != 0 && ((status) & 0x7f) != 0x7f)
#define WIFSTOPPED(status) (((status) & 0xff) == 0x7f)
#define WIFCONTINUED(status) ((status) == 0xffff)

pid_t wait(int *status);
pid_t waitpid(pid_t pid, int *status, int options);
struct rusage;
/* wait3 is available for callers with no rusage output. A non-null rusage
 * request fails with ENOTSUP rather than returning fabricated counters. */
pid_t wait3(int *status, int options, struct rusage *rusage);

#ifdef __cplusplus
}
#endif
