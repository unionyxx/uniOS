#include <errno.h>
#include <sys/wait.h>
#include <termios.h>

#include "shell_internal.h"

namespace {

constexpr int k_max_jobs = 16;
constexpr int k_max_stages = 10;

enum class JobState : uint8_t
{
    Running,
    Stopped,
    Done,
};

struct ShellJob
{
    bool in_use;
    int id;
    pid_t pgid;
    int stage_count;
    pid_t pids[k_max_stages];
    bool active[k_max_stages];
    JobState state;
    int status;
    char command[256];
};

ShellJob g_jobs[k_max_jobs] = {};
int g_next_job_id = 1;
int g_tty_fd = -2;

int wait_status_code(int status)
{
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}

void set_last_status(int status)
{
    if (g_current_shell)
        g_current_shell->last_exit_status = status;
}

int tty_fd()
{
    if (g_tty_fd == -2)
        g_tty_fd = isatty(0) ? 0 : (isatty(1) ? 1 : -1);
    return g_tty_fd;
}

void terminal_set_group(pid_t pgid)
{
    const int fd = tty_fd();
    if (fd >= 0 && pgid > 0)
        (void)tcsetpgrp(fd, pgid);
}

ShellJob *find_job(const char *args, bool include_done)
{
    while (*args == ' ' || *args == '\t' || *args == '%')
        args++;
    int wanted = 0;
    if (*args) {
        char *end = nullptr;
        const long parsed = strtol(args, &end, 10);
        if (parsed <= 0 || (*end != '\0' && *end != ' ' && *end != '\t'))
            return nullptr;
        wanted = static_cast<int>(parsed);
    }

    ShellJob *found = nullptr;
    for (ShellJob &job : g_jobs) {
        if (!job.in_use || (!include_done && job.state == JobState::Done))
            continue;
        if (wanted != 0) {
            if (job.id == wanted)
                return &job;
        } else if (!found || job.id > found->id) {
            found = &job;
        }
    }
    return found;
}

void mark_done_if_reaped(ShellJob &job)
{
    for (int i = 0; i < job.stage_count; i++) {
        if (job.active[i])
            return;
    }
    job.state = JobState::Done;
}

void reap_job(ShellJob &job)
{
    for (int i = 0; i < job.stage_count; i++) {
        if (!job.active[i])
            continue;
        int status = 0;
        const pid_t got = waitpid(job.pids[i], &status, WNOHANG | WUNTRACED | WCONTINUED);
        if (got == job.pids[i]) {
            if (WIFSTOPPED(status)) {
                job.state = JobState::Stopped;
            } else if (WIFCONTINUED(status)) {
                job.state = JobState::Running;
            } else {
                job.active[i] = false;
                if (i == job.stage_count - 1)
                    job.status = wait_status_code(status);
            }
        } else if (got < 0 && errno == ECHILD) {
            job.active[i] = false;
        }
    }
    mark_done_if_reaped(job);
}

void wait_foreground(ShellJob &job)
{
    terminal_set_group(job.pgid);
    // Cover a child that touched the terminal before the parent granted it.
    (void)kill(-job.pgid, SIGCONT);
    job.state = JobState::Running;

    while (job.state == JobState::Running) {
        int status = 0;
        const pid_t got = waitpid(-job.pgid, &status, WUNTRACED | WCONTINUED);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ECHILD) {
                for (int i = 0; i < job.stage_count; i++)
                    job.active[i] = false;
                job.state = JobState::Done;
                break;
            }
            break;
        }

        int stage = -1;
        for (int i = 0; i < job.stage_count; i++) {
            if (job.pids[i] == got) {
                stage = i;
                break;
            }
        }
        if (stage < 0 || !job.active[stage])
            continue;
        if (WIFSTOPPED(status)) {
            job.state = JobState::Stopped;
            break;
        }
        if (WIFCONTINUED(status))
            continue;
        job.active[stage] = false;
        if (stage == job.stage_count - 1)
            job.status = wait_status_code(status);
        mark_done_if_reaped(job);
    }

    terminal_set_group(getpgrp());
    if (job.state == JobState::Stopped)
        printf("[%d]+ Stopped %s\n", job.id, job.command);
    set_last_status(job.status);
}

int register_job(const char *command, const pid_t *pids, int count, pid_t pgid)
{
    int slot = -1;
    for (int i = 0; i < k_max_jobs; i++) {
        if (!g_jobs[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < k_max_jobs; i++) {
            if (g_jobs[i].state == JobState::Done) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0)
        return -1;

    ShellJob &job = g_jobs[slot];
    job = {};
    job.in_use = true;
    job.id = g_next_job_id++;
    job.pgid = pgid;
    job.stage_count = count;
    job.state = JobState::Running;
    job.status = 0;
    for (int i = 0; i < count; i++) {
        job.pids[i] = pids[i];
        job.active[i] = true;
    }
    snprintf(job.command, sizeof(job.command), "%s", command ? command : "");
    return slot;
}

} // namespace

bool shell_job_track(const char *command, const pid_t *pids, int count, pid_t pgid, bool background)
{
    if (!pids || count <= 0 || count > k_max_stages || pgid <= 0)
        return false;
    const int slot = register_job(command, pids, count, pgid);
    if (slot < 0) {
        printf("shell: too many jobs\n");
        (void)kill(-pgid, SIGKILL);
        for (int i = 0; i < count; i++) {
            int status = 0;
            while (waitpid(pids[i], &status, 0) < 0 && errno == EINTR) {
            }
        }
        set_last_status(1);
        return false;
    }

    ShellJob &job = g_jobs[slot];
    if (background) {
        printf("[%d] %d\n", job.id, pgid);
        set_last_status(0);
        return true;
    }

    wait_foreground(job);
    if (job.state == JobState::Done)
        job.in_use = false;
    return true;
}

void shell_job_reap()
{
    for (ShellJob &job : g_jobs) {
        if (job.in_use && job.state != JobState::Done)
            reap_job(job);
    }
}

void cmd_jobs(const char *args)
{
    (void)args;
    shell_job_reap();
    for (const ShellJob &job : g_jobs) {
        if (!job.in_use)
            continue;
        if (job.state == JobState::Running)
            printf("[%d] Running %s\n", job.id, job.command);
        else if (job.state == JobState::Stopped)
            printf("[%d] Stopped %s\n", job.id, job.command);
        else
            printf("[%d] Done(%d) %s\n", job.id, job.status, job.command);
    }
}

void cmd_fg(const char *args)
{
    shell_job_reap();
    ShellJob *job = find_job(args, false);
    if (!job) {
        printf("fg: no such job\n");
        set_last_status(1);
        return;
    }
    printf("%s\n", job->command);
    wait_foreground(*job);
    if (job->state == JobState::Done)
        job->in_use = false;
}

void cmd_bg(const char *args)
{
    shell_job_reap();
    ShellJob *job = find_job(args, false);
    if (!job) {
        printf("bg: no such job\n");
        set_last_status(1);
        return;
    }
    // The last sampled state may predate the child's stop. Always continue
    // the group; an already-running job accepts SIGCONT harmlessly.
    (void)kill(-job->pgid, SIGCONT);
    job->state = JobState::Running;
    printf("[%d]+ %s &\n", job->id, job->command);
    set_last_status(0);
}
