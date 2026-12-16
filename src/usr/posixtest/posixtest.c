// posixtest.elf - named POSIX conformance baseline cases (debug boot + CLI).

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "syscall.h"
#include "unistd.h"

#define SELF_PATH "/bin/posixtest.elf"
#define CHILD_WAIT_STEPS 1000
#define CHILD_WAIT_SLICE_MS 5

static char g_detail[256];
static volatile int g_signal_calls;
static volatile int g_signal_last;

static bool fail(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    (void)vsnprintf(g_detail, sizeof(g_detail), format, args);
    va_end(args);
    return false;
}

static void record_signal(int signal)
{
    g_signal_last = signal;
    g_signal_calls++;
}

static bool bounded_string(const char *text, size_t capacity)
{
    for (size_t i = 0; i < capacity; i++) {
        if (text[i] == '\0')
            return true;
    }
    return false;
}

/* Returns the child pid when reaped, 0 on timeout, or -1 on a wait error. */
static pid_t collect_child(pid_t *child, int *status)
{
    for (int step = 0; step < CHILD_WAIT_STEPS; step++) {
        const pid_t got = waitpid(*child, status, WNOHANG);
        if (got == *child) {
            *child = -1;
            return got;
        }
        if (got < 0) {
            const int error = errno;
            if (error == ECHILD)
                *child = -1;
            (void)fail("waitpid failed: errno=%d", error);
            return -1;
        }
        sleep_ms(CHILD_WAIT_SLICE_MS);
    }
    (void)fail("waitpid timed out");
    return 0;
}

static bool destroy_child(pid_t *child)
{
    if (*child <= 0)
        return true;

    (void)kill(*child, SIGKILL);
    for (int step = 0; step < CHILD_WAIT_STEPS; step++) {
        int status = 0;
        const pid_t got = waitpid(*child, &status, WNOHANG);
        if (got == *child || (got < 0 && errno == ECHILD)) {
            *child = -1;
            return true;
        }
        if (got < 0)
            return false;
        sleep_ms(CHILD_WAIT_SLICE_MS);
    }
    return false;
}

static bool finish_child(pid_t *child, bool ok)
{
    if (*child > 0 && !destroy_child(child)) {
        if (g_detail[0] == '\0')
            (void)fail("child cleanup timed out");
        return false;
    }
    return ok;
}

static bool case_abi_errno(void)
{
    char byte = 0;
    errno = 0;
    if (read(-1, &byte, 1) != -1 || errno != EBADF)
        return fail("read(-1) did not report EBADF: errno=%d", errno);

    errno = 0;
    if (close(-1) != -1 || errno != EBADF)
        return fail("close(-1) did not report EBADF: errno=%d", errno);

    errno = 0;
    const int fd = open("/no/such/posixtest-file", O_RDONLY);
    if (fd >= 0) {
        (void)close(fd);
        return fail("open of a missing path succeeded");
    }
    if (errno != ENOENT)
        return fail("open of a missing path did not report ENOENT: errno=%d", errno);
    return true;
}

static bool case_abi_unknown_syscall(void)
{
    const int64_t result = (int64_t)syscall0(UINT64_MAX);
    if (result != -ENOSYS)
        return fail("unknown syscall returned %lld, expected %d", (long long)result, -ENOSYS);
    return true;
}

static bool case_abi_native_sysinfo(void)
{
    struct SystemProfile profile;
    memset(&profile, 0xA5, sizeof(profile));
    if (get_sysinfo(&profile) != 0)
        return fail("get_sysinfo failed: errno=%d", errno);
    if (!bounded_string(profile.kernel_commit, sizeof(profile.kernel_commit)) ||
        !bounded_string(profile.bootloader_name, sizeof(profile.bootloader_name)) ||
        !bounded_string(profile.bootloader_version, sizeof(profile.bootloader_version)))
        return fail("a system-profile string is not terminated");
    if (strcmp(profile.kernel_commit, GIT_COMMIT) != 0)
        return fail("kernel commit '%s' does not match build commit '%s'", profile.kernel_commit, GIT_COMMIT);
    if (strcmp(profile.bootloader_name, "Meridian") != 0)
        return fail("bootloader is '%s', expected Meridian", profile.bootloader_name);
    if (profile.timer_hz == 0 || profile.cpu_count == 0)
        return fail("invalid native profile: timer_hz=%u cpu_count=%u", profile.timer_hz, profile.cpu_count);
#ifdef DEBUG
    const uint8_t expected_debug = 1;
#else
    const uint8_t expected_debug = 0;
#endif
    if (profile.kernel_build_debug != expected_debug)
        return fail("debug flag is %u, expected %u", profile.kernel_build_debug, expected_debug);
    for (size_t i = 0; i < sizeof(profile.reserved); i++) {
        if (profile.reserved[i] != 0)
            return fail("reserved system-profile byte %u is nonzero", (unsigned int)i);
    }
    return true;
}

static bool case_process_ids(void)
{
    const pid_t pid = getpid();
    const pid_t tid = gettid();
    const pid_t parent = getppid();
    if (pid <= 0)
        return fail("getpid returned %d", pid);
    if (tid != pid)
        return fail("process leader gettid=%d does not match getpid=%d", tid, pid);
    if (parent < 0 || parent == pid)
        return fail("invalid parent id %d for pid %d", parent, pid);
    if (kill(pid, 0) != 0)
        return fail("signal-0 lookup of own pid failed: errno=%d", errno);

    errno = 0;
    if (kill(999999, 0) != -1 || errno != ESRCH)
        return fail("missing-pid lookup did not report ESRCH: errno=%d", errno);
    return true;
}

static bool case_process_fork_exec_wait(void)
{
    const pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0)
        return fail("fork failed: errno=%d", errno);
    if (child == 0) {
        char parent_text[16];
        (void)snprintf(parent_text, sizeof(parent_text), "%d", parent);
        execl(SELF_PATH, "posixtest-exec", "--exec-child", parent_text, (char *)NULL);
        _exit(127);
    }

    int status = 0;
    const pid_t expected = child;
    const pid_t got = collect_child(&child, &status);
    bool ok = got == expected;
    if (ok && (!WIFEXITED(status) || WEXITSTATUS(status) != 42))
        ok = fail("fork/exec child produced wait status 0x%x, expected exit 42", status);
    return finish_child(&child, ok);
}

static int groups_child_checks(pid_t parent, pid_t parent_group, pid_t parent_session)
{
    if (getppid() != parent)
        return 10;
    if (getpgrp() != parent_group || getpgid(0) != parent_group || getpgid(parent) != parent_group ||
        getsid(0) != parent_session)
        return 11;
    if (setsid() != getpid())
        return 12;
    if (getpgrp() != getpid() || getpgid(0) != getpid() || getsid(0) != getpid() || getpgid(parent) != parent_group)
        return 13;
    errno = 0;
    if (setsid() != -1 || errno != EPERM)
        return 14;
    return 0;
}

static bool case_process_groups_sessions(void)
{
    const pid_t self = getpid();
    const pid_t group = getpgrp();
    const pid_t session = getsid(0);
    if (group <= 0 || session <= 0)
        return fail("invalid own group/session ids: group=%d session=%d", group, session);
    if (getpgid(0) != group || getpgid(self) != group || getsid(self) != session)
        return fail("own id queries disagree: group=%d session=%d", group, session);

    errno = 0;
    if (getpgid(999999) != -1 || errno != ESRCH)
        return fail("getpgid of a missing pid did not report ESRCH: errno=%d", errno);
    errno = 0;
    if (getsid(999999) != -1 || errno != ESRCH)
        return fail("getsid of a missing pid did not report ESRCH: errno=%d", errno);

    const pid_t parent_group = group;
    const pid_t parent_session = session;
    pid_t child = fork();
    if (child < 0)
        return fail("fork failed: errno=%d", errno);
    if (child == 0)
        _exit(groups_child_checks(self, parent_group, parent_session));

    int status = 0;
    const pid_t expected = child;
    const pid_t got = collect_child(&child, &status);
    bool ok = got == expected;
    if (ok && (!WIFEXITED(status) || WEXITSTATUS(status) != 0))
        ok = fail("group/session child check failed: status=0x%x check=%d", status,
                  WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return finish_child(&child, ok);
}

static bool case_process_signal_wait(void)
{
    pid_t child = fork();
    if (child < 0)
        return fail("fork failed: errno=%d", errno);
    if (child == 0) {
        /* Self-terminate eventually even if the parent cannot clean up. */
        for (int i = 0; i < 1000; i++)
            sleep_ms(10);
        _exit(90);
    }

    if (kill(child, SIGKILL) != 0) {
        const bool ok = fail("SIGKILL of child failed: errno=%d", errno);
        return finish_child(&child, ok);
    }

    int status = 0;
    const pid_t expected = child;
    const pid_t got = collect_child(&child, &status);
    bool ok = got == expected;
    if (ok && (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL))
        ok = fail("signal death produced wait status 0x%x", status);
    if (ok) {
        errno = 0;
        if (waitpid(expected, &status, WNOHANG) != -1 || errno != ECHILD)
            ok = fail("reaped child remained waitable: errno=%d", errno);
    }
    return finish_child(&child, ok);
}

static bool case_signal_mask_pending_action(void)
{
    bool ok = false;
    bool mask_saved = false;
    bool action_saved = false;
    bool ignore_saved = false;
    sigset_t old_mask;
    struct sigaction old_action;
    struct sigaction old_ignore;

    sigset_t clear;
    sigemptyset(&clear);
    if (sigprocmask(SIG_SETMASK, &clear, &old_mask) != 0)
        return fail("initial sigprocmask failed: errno=%d", errno);
    mask_saved = true;

    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = record_signal;
    if (sigaction(SIGUSR1, &action, &old_action) != 0) {
        (void)fail("sigaction install failed: errno=%d", errno);
        goto out;
    }
    action_saved = true;

    g_signal_calls = 0;
    g_signal_last = 0;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &set, NULL) != 0 || kill(getpid(), SIGUSR1) != 0) {
        (void)fail("blocking or raising SIGUSR1 failed: errno=%d", errno);
        goto out;
    }

    sigset_t pending;
    if (g_signal_calls != 0 || sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 1) {
        (void)fail("blocked SIGUSR1 was not left pending: calls=%d errno=%d", g_signal_calls, errno);
        goto out;
    }

    struct sigaction query;
    memset(&query, 0, sizeof(query));
    if (sigaction(SIGUSR1, NULL, &query) != 0 || query.sa_handler != record_signal ||
        (query.sa_flags & SA_RESTORER) != 0 || query.sa_restorer != NULL) {
        (void)fail("sigaction query did not preserve the public caught disposition");
        goto out;
    }

    if (sigprocmask(SIG_UNBLOCK, &set, NULL) != 0 || g_signal_calls != 1 || g_signal_last != SIGUSR1 ||
        sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1) != 0) {
        (void)fail("unblocking did not deliver one pending SIGUSR1: calls=%d errno=%d", g_signal_calls, errno);
        goto out;
    }

    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_IGN;
    if (sigaction(SIGUSR2, &action, &old_ignore) != 0) {
        (void)fail("SIG_IGN install failed: errno=%d", errno);
        goto out;
    }
    ignore_saved = true;
    if (kill(getpid(), SIGUSR2) != 0 || sigpending(&pending) != 0 || sigismember(&pending, SIGUSR2) != 0 ||
        g_signal_calls != 1) {
        (void)fail("ignored SIGUSR2 was not discarded: calls=%d errno=%d", g_signal_calls, errno);
        goto out;
    }
    memset(&query, 0, sizeof(query));
    if (sigaction(SIGUSR2, NULL, &query) != 0 || query.sa_handler != SIG_IGN) {
        (void)fail("sigaction query did not preserve SIG_IGN");
        goto out;
    }

    ok = true;

out:
    /* Drain a pending SIGUSR1 while its caught disposition is still active;
     * restoring the default first could make cleanup fatal on a failure path. */
    if (action_saved && sigprocmask(SIG_UNBLOCK, &set, NULL) != 0) {
        (void)fail("failed to drain SIGUSR1 before restoration: errno=%d", errno);
        return false;
    }
    if (ignore_saved && sigaction(SIGUSR2, &old_ignore, NULL) != 0)
        ok = fail("failed to restore SIGUSR2 disposition: errno=%d", errno);
    if (action_saved && sigaction(SIGUSR1, &old_action, NULL) != 0)
        ok = fail("failed to restore SIGUSR1 disposition: errno=%d", errno);
    if (mask_saved && sigprocmask(SIG_SETMASK, &old_mask, NULL) != 0)
        ok = fail("failed to restore signal mask: errno=%d", errno);
    return ok;
}

static int fork_disposition_child_checks(void)
{
    int failures = 0;
    struct sigaction query;
    memset(&query, 0, sizeof(query));
    if (sigaction(SIGUSR1, NULL, &query) != 0)
        failures |= 1;
    else if (query.sa_handler != record_signal)
        failures |= 2;
    memset(&query, 0, sizeof(query));
    if (sigaction(SIGUSR2, NULL, &query) != 0)
        failures |= 4;
    else if (query.sa_handler != SIG_IGN)
        failures |= 8;
    return failures;
}

static bool case_signal_fork_disposition(void)
{
    bool ok = false;
    bool action_saved = false;
    bool ignore_saved = false;
    struct sigaction old_action;
    struct sigaction old_ignore;
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = record_signal;
    if (sigaction(SIGUSR1, &action, &old_action) != 0)
        return fail("caught-disposition setup failed: errno=%d", errno);
    action_saved = true;
    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_IGN;
    if (sigaction(SIGUSR2, &action, &old_ignore) != 0) {
        (void)fail("ignored-disposition setup failed: errno=%d", errno);
        goto out;
    }
    ignore_saved = true;

    pid_t child = fork();
    if (child < 0) {
        (void)fail("fork failed: errno=%d", errno);
        goto out;
    }
    if (child == 0)
        _exit(fork_disposition_child_checks());

    int status = 0;
    const pid_t expected = child;
    const pid_t got = collect_child(&child, &status);
    ok = got == expected;
    if (ok && (!WIFEXITED(status) || WEXITSTATUS(status) != 0))
        ok = fail("fork did not preserve dispositions: status=0x%x check=%d", status,
                  WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    if (!finish_child(&child, ok))
        ok = false;

out:
    if (ignore_saved && sigaction(SIGUSR2, &old_ignore, NULL) != 0)
        ok = fail("failed to restore SIGUSR2 disposition: errno=%d", errno);
    if (action_saved && sigaction(SIGUSR1, &old_action, NULL) != 0)
        ok = fail("failed to restore SIGUSR1 disposition: errno=%d", errno);
    return ok;
}

struct TestCase
{
    const char *name;
    bool (*run)(void);
    const char *xfail_reason;
};

static const struct TestCase g_cases[] = {
    {"abi.errno", case_abi_errno, NULL},
    {"abi.native_sysinfo", case_abi_native_sysinfo, NULL},
    {"abi.unknown_syscall_enosys", case_abi_unknown_syscall,
     "unknown syscall dispatch returns raw -1 instead of -ENOSYS"},
    {"process.ids", case_process_ids, NULL},
    {"process.fork_exec_wait", case_process_fork_exec_wait, NULL},
    {"process.signal_wait", case_process_signal_wait, NULL},
    {"process.groups_sessions", case_process_groups_sessions, NULL},
    {"signal.mask_pending_action", case_signal_mask_pending_action, NULL},
    {"signal.fork_caught_disposition", case_signal_fork_disposition,
     "fork resets caught dispositions instead of inheriting them"},
};

#define CASE_COUNT (sizeof(g_cases) / sizeof(g_cases[0]))

static int run_case(const struct TestCase *test)
{
    g_detail[0] = '\0';
    const bool passed = test->run();
    const char *result;
    if (test->xfail_reason)
        result = passed ? "XPASS" : "XFAIL";
    else
        result = passed ? "PASS" : "FAIL";

    char line[1024];
    (void)snprintf(line, sizeof(line), "posixtest case=%s result=%s%s%s%s%s\n", test->name, result,
                   g_detail[0] ? " detail=" : "", g_detail, test->xfail_reason ? " expectation=" : "",
                   test->xfail_reason ? test->xfail_reason : "");
    (void)write(1, line, strlen(line));

    if (test->xfail_reason)
        return passed ? 2 : 1;
    return passed ? 0 : -1;
}

static void usage(void)
{
    (void)fprintf(stderr, "usage: posixtest.elf [--list | --case <name>]\n");
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--exec-child") == 0) {
        if (strcmp(argv[0], "posixtest-exec") != 0)
            return 60;
        if (getppid() != atoi(argv[2]))
            return 61;
        return 42;
    }

    if (argc == 2 && strcmp(argv[1], "--list") == 0) {
        for (size_t i = 0; i < CASE_COUNT; i++)
            (void)printf("%s\n", g_cases[i].name);
        return 0;
    }

    const struct TestCase *selected = NULL;
    if (argc == 3 && strcmp(argv[1], "--case") == 0) {
        for (size_t i = 0; i < CASE_COUNT; i++) {
            if (strcmp(argv[2], g_cases[i].name) == 0) {
                selected = &g_cases[i];
                break;
            }
        }
        if (!selected) {
            (void)fprintf(stderr, "posixtest: unknown case '%s'\n", argv[2]);
            usage();
            return 2;
        }
    } else if (argc != 1) {
        usage();
        return 2;
    }

    int total = 0;
    int pass = 0;
    int failed = 0;
    int xfail = 0;
    int xpass = 0;
    for (size_t i = 0; i < CASE_COUNT; i++) {
        if (selected && &g_cases[i] != selected)
            continue;
        total++;
        const int outcome = run_case(&g_cases[i]);
        if (outcome == 0)
            pass++;
        else if (outcome == 1)
            xfail++;
        else if (outcome == 2)
            xpass++;
        else
            failed++;
    }

    const bool baseline = failed == 0 && xpass == 0;
    (void)printf("posixtest summary total=%d pass=%d fail=%d xfail=%d xpass=%d\n", total, pass, failed, xfail, xpass);
    (void)printf("posixtest baseline=%s\n", baseline ? "PASS" : "FAIL");
    return baseline ? 0 : 1;
}
