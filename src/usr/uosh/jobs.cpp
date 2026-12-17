#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "uosh.h"

namespace {

constexpr int kMaxJobs = 32;
constexpr int kMaxStages = 32;

enum class JobState : unsigned char
{
    Running,
    Stopped,
    Done,
};

struct Job
{
    int id;
    pid_t pgid;
    int stage_count;
    int status;
    pid_t pids[kMaxStages];
    bool in_use;
    JobState state;
    bool active[kMaxStages];
    UoshJobCleanup cleanup;
    void *cleanup_context;
    char command[512];
};

Job g_jobs[kMaxJobs];
int g_next_job_id = 1;
int g_tty_fd = -2;

int status_code(int status)
{
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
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

Job *find_job(const char *argument, bool include_done)
{
    int wanted = 0;
    if (argument && *argument) {
        const char *text = argument;
        while (*text == '%')
            text++;
        char *end = nullptr;
        const long parsed = strtol(text, &end, 10);
        if (parsed <= 0 || !end || *end != '\0')
            return nullptr;
        wanted = (int)parsed;
    }

    Job *found = nullptr;
    for (Job &job : g_jobs) {
        if (!job.in_use || (!include_done && job.state == JobState::Done))
            continue;
        if (wanted) {
            if (job.id == wanted)
                return &job;
        } else if (!found || job.id > found->id) {
            found = &job;
        }
    }
    return found;
}

void mark_done(Job &job)
{
    for (int i = 0; i < job.stage_count; i++) {
        if (job.active[i])
            return;
    }
    job.state = JobState::Done;
    if (job.cleanup) {
        UoshJobCleanup cleanup = job.cleanup;
        void *context = job.cleanup_context;
        job.cleanup = nullptr;
        job.cleanup_context = nullptr;
        cleanup(context);
    }
}

void reap_job(Job &job)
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
                    job.status = status_code(status);
            }
        } else if (got < 0 && errno == ECHILD) {
            job.active[i] = false;
        }
    }
    mark_done(job);
}

void wait_foreground(Job &job)
{
    terminal_set_group(job.pgid);
    // A child may stop on the terminal before the parent transfers it.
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
            job.status = status_code(status);
        mark_done(job);
    }

    terminal_set_group(getpgrp());
    if (job.state == JobState::Stopped)
        printf("[%d]+ Stopped %s\n", job.id, job.command);
    g_uosh_last_status = job.status;
}

int register_job(const char *command, const pid_t *pids, int count, pid_t pgid, UoshJobCleanup cleanup,
                 void *cleanup_context)
{
    int slot = -1;
    for (int i = 0; i < kMaxJobs; i++) {
        if (!g_jobs[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < kMaxJobs; i++) {
            if (g_jobs[i].state == JobState::Done) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0)
        return -1;

    Job &job = g_jobs[slot];
    job = {};
    job.in_use = true;
    job.id = g_next_job_id++;
    job.pgid = pgid;
    job.stage_count = count;
    job.state = JobState::Running;
    job.cleanup = cleanup;
    job.cleanup_context = cleanup_context;
    for (int i = 0; i < count; i++) {
        job.pids[i] = pids[i];
        job.active[i] = true;
    }
    snprintf(job.command, sizeof(job.command), "%s", command ? command : "");
    return slot;
}

} // namespace

bool uosh_job_track(const char *command, const pid_t *pids, int count, pid_t pgid, bool background,
                    UoshJobCleanup cleanup, void *cleanup_context)
{
    if (!pids || count <= 0 || count > kMaxStages || pgid <= 0) {
        if (cleanup)
            cleanup(cleanup_context);
        return false;
    }
    const int slot = register_job(command, pids, count, pgid, cleanup, cleanup_context);
    if (slot < 0) {
        fprintf(stderr, "uosh: too many jobs\n");
        (void)kill(-pgid, SIGKILL);
        for (int i = 0; i < count; i++) {
            int status;
            while (waitpid(pids[i], &status, 0) < 0 && errno == EINTR) {
            }
        }
        g_uosh_last_status = 1;
        if (cleanup)
            cleanup(cleanup_context);
        return false;
    }

    Job &job = g_jobs[slot];
    if (background) {
        printf("[%d] %d\n", job.id, (int)pgid);
        g_uosh_last_status = 0;
        return true;
    }
    wait_foreground(job);
    if (job.state == JobState::Done)
        job.in_use = false;
    return true;
}

void uosh_job_reap()
{
    for (Job &job : g_jobs) {
        if (job.in_use && job.state != JobState::Done)
            reap_job(job);
    }
}

int uosh_jobs_command(int argc, char **argv)
{
    if (argc != 1) {
        fprintf(stderr, "jobs: usage: jobs\n");
        return 2;
    }
    (void)argv;
    uosh_job_reap();
    for (Job &job : g_jobs) {
        if (!job.in_use)
            continue;
        if (job.state == JobState::Running)
            printf("[%d] Running %s\n", job.id, job.command);
        else if (job.state == JobState::Stopped)
            printf("[%d] Stopped %s\n", job.id, job.command);
        else {
            printf("[%d] Done(%d) %s\n", job.id, job.status, job.command);
            job.in_use = false;
        }
    }
    return 0;
}

int uosh_fg_command(int argc, char **argv)
{
    if (argc > 2) {
        fprintf(stderr, "fg: usage: fg [%%job]\n");
        return 2;
    }
    uosh_job_reap();
    Job *job = find_job(argc == 2 ? argv[1] : nullptr, false);
    if (!job) {
        fprintf(stderr, "fg: no such job\n");
        return 1;
    }
    printf("%s\n", job->command);
    wait_foreground(*job);
    if (job->state == JobState::Done)
        job->in_use = false;
    return g_uosh_last_status;
}

int uosh_bg_command(int argc, char **argv)
{
    if (argc > 2) {
        fprintf(stderr, "bg: usage: bg [%%job]\n");
        return 2;
    }
    uosh_job_reap();
    Job *job = find_job(argc == 2 ? argv[1] : nullptr, false);
    if (!job) {
        fprintf(stderr, "bg: no such job\n");
        return 1;
    }
    (void)kill(-job->pgid, SIGCONT);
    job->state = JobState::Running;
    printf("[%d]+ %s &\n", job->id, job->command);
    return 0;
}
