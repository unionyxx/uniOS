// threadtest.elf - boot-launched userspace self-test (debug builds).
// The scenarios map 1:1 onto the summary line the smoke suite greps, and
// that summary is the ONLY log line containing '=': its field tokens are the
// unambiguous serial markers. Every scenario is deterministic - the timedwait
// cycles anchor each producer delay to the consumer's announced park instead
// of relying on scheduling latency.
//
// The exec scenario re-executes this binary with an argument vector; the new
// image checks what it was started with and reports through its exit status.

#include <ctype.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <math.h>
#include <path.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <uapi/fs.h>
#include <uapi/syscalls.h>
#include <uapi/tcb.h>
#include <utime.h>

#include "../apps/terminal/terminal_input.h"
#include "../libc/config_utils.h"
#include "../libc/err.h"
#include "../libc/syscall.h"
#include "../libmedia/media_audio.h"
#include "log.h"
#include "pthread.h"
#include "unistd.h"

#define LOG_SCOPE "threadtest"

#define MUTEX_THREADS 4
#define MUTEX_ITERS 2500
#define COND_CYCLES 6
#define BCAST_CONSUMERS 3
#define JOIN_WORKERS 4
#define TLS_THREADS 4
#define TLS_INCS 5000
#define TLS_CANARY 0x1CC0FFEEu
#define HANDSHAKE_TIMEOUT_MS 2000

#define SELF_PATH "/bin/threadtest.elf"
#define EXEC_MARKER "UNIOS-exec-check"

static int64_t filesystem_type(const char *path)
{
    struct statfs info;
    return statfs(path, &info) == 0 ? info.f_type : 0;
}

/* The kernel net self-test's HTTP server on the slirp host. */
#define NET_TEST_HOST "10.0.2.2"
#define NET_TEST_PORT 8931

/* ---- create: plain return through the exit shim, join collects the return
 * value, and an fd the thread opened stays usable for the leader (the fd
 * table is shared live, not copied at create). */

static int g_thread_fd;

static void *create_worker(void *arg)
{
    (void)arg;
    g_thread_fd = open("/etc/system.conf", O_RDONLY);
    return (void *)(intptr_t)0x1234321;
}

static bool scenario_create(void)
{
    g_thread_fd = -1;

    pthread_t tid;
    int rc = pthread_create(&tid, NULL, create_worker, NULL);
    if (rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario create: pthread_create failed: %d", rc);
        return false;
    }

    void *retval = NULL;
    rc = pthread_join(tid, &retval);
    if (rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario create: pthread_join failed: %d", rc);
        return false;
    }
    if ((intptr_t)retval != 0x1234321) {
        LOG_ERROR(LOG_SCOPE, "scenario create: join collected return value %ld", (long)(intptr_t)retval);
        return false;
    }

    if (g_thread_fd < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario create: thread open failed: %d", g_thread_fd);
        return false;
    }
    struct stat probe = {0};
    int stat_rc = stat("/etc/system.conf", &probe);
    if (stat_rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario create: stat of the probe file failed: %d", stat_rc);
        return false;
    }
    struct stat fd_st = {0};
    if (fstat(g_thread_fd, &fd_st) != 0 || fd_st.st_size != probe.st_size) {
        LOG_ERROR(LOG_SCOPE, "scenario create: the thread-opened fd sizes the file at %lld, expected %lld",
                  (long long)fd_st.st_size, (long long)probe.st_size);
        return false;
    }

    close(g_thread_fd);
    return true;
}

/* ---- mutex: N threads hammer one counter under the mutex; a lost update
 * or a broken wake handoff shows up as a short count. */

static pthread_mutex_t g_stress_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_stress_counter;

static void *stress_worker(void *arg)
{
    uint64_t iters = (uint64_t)(uintptr_t)arg;
    for (uint64_t i = 0; i < iters; i++) {
        pthread_mutex_lock(&g_stress_mutex);
        g_stress_counter++;
        pthread_mutex_unlock(&g_stress_mutex);
    }
    return NULL;
}

static bool scenario_mutex(void)
{
    g_stress_counter = 0;

    pthread_t tids[MUTEX_THREADS];
    for (int i = 0; i < MUTEX_THREADS; i++) {
        int rc = pthread_create(&tids[i], NULL, stress_worker, (void *)(uintptr_t)MUTEX_ITERS);
        if (rc != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario mutex: pthread_create %d failed: %d", i, rc);
            return false;
        }
    }
    for (int i = 0; i < MUTEX_THREADS; i++) {
        int rc = pthread_join(tids[i], NULL);
        if (rc != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario mutex: pthread_join %d failed: %d", i, rc);
            return false;
        }
    }

    if (g_stress_counter != (uint64_t)MUTEX_THREADS * (uint64_t)MUTEX_ITERS) {
        LOG_ERROR(LOG_SCOPE, "scenario mutex: counter is %llu, expected %llu", (unsigned long long)g_stress_counter,
                  (unsigned long long)(MUTEX_THREADS * MUTEX_ITERS));
        return false;
    }
    return true;
}

/* ---- cond: producer/consumer cycles of pthread_cond_timedwait. The
 * consumer publishes g_wait_cycle while holding the mutex right before it
 * parks; the producer waits for that publication, so its produce delay is
 * anchored to the actual park. Timeout cycles: delay dwarfs the deadline, so
 * the deadline must fire first. Wake cycles: no delay, so the signal (or its
 * EAGAIN re-validation) must win against a deadline it never approaches. A
 * broadcast phase then serves several parked waiters at once. */

static pthread_mutex_t g_cond_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;

static const uint64_t g_cond_deadline_ms[COND_CYCLES] = {100, 100, 2000, 100, 2000, 100};
static const uint64_t g_cond_delay_ms[COND_CYCLES] = {300, 300, 0, 300, 0, 300};
static const bool g_cond_expect_timeout[COND_CYCLES] = {true, true, false, true, false, true};

static struct timespec deadline_after_ms(uint64_t milliseconds)
{
    struct timespec deadline = {0};
    (void)clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += (time_t)(milliseconds / 1000);
    deadline.tv_nsec += (long)(milliseconds % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }
    return deadline;
}

static volatile int g_wait_cycle = -1;
static volatile uint32_t g_cond_items;
static int g_cond_timeouts[COND_CYCLES];
static int g_cond_wakes[COND_CYCLES];
static int g_cond_bad_errs;

static void *cond_consumer(void *arg)
{
    (void)arg;
    for (int i = 0; i < COND_CYCLES; i++) {
        pthread_mutex_lock(&g_cond_mutex);
        g_wait_cycle = i;
        while (g_cond_items == 0) {
            const struct timespec deadline = deadline_after_ms(g_cond_deadline_ms[i]);
            int err = pthread_cond_timedwait(&g_cond, &g_cond_mutex, &deadline);
            if (err == ETIMEDOUT)
                g_cond_timeouts[i]++;
            else if (err == 0)
                g_cond_wakes[i]++;
            else
                g_cond_bad_errs++;
        }
        g_cond_items = 0;
        pthread_mutex_unlock(&g_cond_mutex);
    }
    return NULL;
}

static volatile uint32_t g_bcast_servings;
static volatile int g_bcast_served;
static volatile int g_bcast_arrived;

static void *bcast_consumer(void *arg)
{
    uintptr_t idx = (uintptr_t)arg;

    pthread_mutex_lock(&g_cond_mutex);
    g_bcast_arrived++;
    while (g_bcast_servings == 0)
        pthread_cond_wait(&g_cond, &g_cond_mutex);
    g_bcast_servings--;
    g_bcast_served++;
    pthread_mutex_unlock(&g_cond_mutex);

    return (void *)(intptr_t)(100 + (int)idx);
}

static bool wait_for_cond_consumer(int cycle)
{
    for (uint32_t waited = 0; g_wait_cycle != cycle && waited < HANDSHAKE_TIMEOUT_MS; waited += 2)
        sleep_ms(2);
    if (g_wait_cycle != cycle) {
        LOG_ERROR(LOG_SCOPE, "scenario cond: consumer never reached cycle %d, stuck at %d", cycle, g_wait_cycle);
        return false;
    }
    return true;
}

static bool scenario_cond(void)
{
    g_cond_items = 0;
    g_cond_bad_errs = 0;
    for (int i = 0; i < COND_CYCLES; i++) {
        g_cond_timeouts[i] = 0;
        g_cond_wakes[i] = 0;
    }
    g_bcast_servings = 0;
    g_bcast_served = 0;
    g_bcast_arrived = 0;

    pthread_t consumer;
    int rc = pthread_create(&consumer, NULL, cond_consumer, NULL);
    if (rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario cond: pthread_create failed: %d", rc);
        return false;
    }

    for (int i = 0; i < COND_CYCLES; i++) {
        if (!wait_for_cond_consumer(i))
            return false;
        sleep_ms((uint32_t)g_cond_delay_ms[i]);
        pthread_mutex_lock(&g_cond_mutex);
        g_cond_items = 1;
        pthread_cond_signal(&g_cond);
        pthread_mutex_unlock(&g_cond_mutex);
    }

    rc = pthread_join(consumer, NULL);
    if (rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario cond: consumer join failed: %d", rc);
        return false;
    }

    if (g_cond_bad_errs != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario cond: timedwait reported %d unexpected errors", g_cond_bad_errs);
        return false;
    }
    for (int i = 0; i < COND_CYCLES; i++) {
        if (g_cond_expect_timeout[i] ? g_cond_timeouts[i] == 0 : (g_cond_timeouts[i] != 0 || g_cond_wakes[i] == 0)) {
            LOG_ERROR(LOG_SCOPE, "scenario cond: cycle %d woke with %d timeouts and %d wakes", i, g_cond_timeouts[i],
                      g_cond_wakes[i]);
            return false;
        }
    }

    pthread_t tids[BCAST_CONSUMERS];
    for (int i = 0; i < BCAST_CONSUMERS; i++) {
        rc = pthread_create(&tids[i], NULL, bcast_consumer, (void *)(uintptr_t)i);
        if (rc != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario cond: broadcast pthread_create %d failed: %d", i, rc);
            return false;
        }
    }

    for (uint32_t waited = 0; g_bcast_arrived < BCAST_CONSUMERS && waited < HANDSHAKE_TIMEOUT_MS; waited += 2)
        sleep_ms(2);
    if (g_bcast_arrived < BCAST_CONSUMERS) {
        LOG_ERROR(LOG_SCOPE, "scenario cond: only %d of %d broadcast consumers parked", g_bcast_arrived,
                  BCAST_CONSUMERS);
        return false;
    }
    pthread_mutex_lock(&g_cond_mutex);
    g_bcast_servings = BCAST_CONSUMERS;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_cond_mutex);

    for (int i = 0; i < BCAST_CONSUMERS; i++) {
        void *retval = NULL;
        rc = pthread_join(tids[i], &retval);
        if (rc != 0 || (intptr_t)retval != 100 + i) {
            LOG_ERROR(LOG_SCOPE, "scenario cond: broadcast consumer %d join failed: %d (retval %ld)", i, rc,
                      (long)(intptr_t)retval);
            return false;
        }
    }
    if (g_bcast_served != BCAST_CONSUMERS) {
        LOG_ERROR(LOG_SCOPE, "scenario cond: broadcast served %d of %d consumers", g_bcast_served, BCAST_CONSUMERS);
        return false;
    }
    return true;
}

/* ---- join: workers compute distinct results over once-initialized shared
 * data (pthread_once) and a shared tally under the rwlock, signal completion
 * through a condvar, and every join reaps one thread and reports its value;
 * a second waitpid on a joined tid must be ECHILD. */

static pthread_once_t g_join_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_join_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_join_cond = PTHREAD_COND_INITIALIZER;
static pthread_rwlock_t g_join_rwlock = PTHREAD_RWLOCK_INITIALIZER;

static volatile int g_once_runs;
static volatile uint64_t g_join_base;
static volatile uint64_t g_join_tally;
static volatile int g_join_completed;

static void join_once_init(void)
{
    g_once_runs++;
    g_join_base = 7;
}

static void *join_worker(void *arg)
{
    uintptr_t idx = (uintptr_t)arg;

    pthread_once(&g_join_once, join_once_init);

    pthread_rwlock_rdlock(&g_join_rwlock);
    uint64_t base = g_join_base;
    pthread_rwlock_unlock(&g_join_rwlock);

    pthread_rwlock_wrlock(&g_join_rwlock);
    g_join_tally++;
    pthread_rwlock_unlock(&g_join_rwlock);

    pthread_mutex_lock(&g_join_mutex);
    g_join_completed++;
    pthread_cond_signal(&g_join_cond);
    pthread_mutex_unlock(&g_join_mutex);

    return (void *)(intptr_t)(base * 100 + (uint64_t)idx);
}

static bool scenario_join(void)
{
    g_join_completed = 0;

    pthread_t tids[JOIN_WORKERS];
    for (int i = 0; i < JOIN_WORKERS; i++) {
        int rc = pthread_create(&tids[i], NULL, join_worker, (void *)(uintptr_t)i);
        if (rc != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario join: pthread_create %d failed: %d", i, rc);
            return false;
        }
    }

    pthread_mutex_lock(&g_join_mutex);
    while (g_join_completed < JOIN_WORKERS)
        pthread_cond_wait(&g_join_cond, &g_join_mutex);
    pthread_mutex_unlock(&g_join_mutex);

    for (int i = 0; i < JOIN_WORKERS; i++) {
        void *retval = NULL;
        int rc = pthread_join(tids[i], &retval);
        if (rc != 0 || (intptr_t)retval != 700 + i) {
            LOG_ERROR(LOG_SCOPE, "scenario join: worker %d join failed: %d (retval %ld)", i, rc,
                      (long)(intptr_t)retval);
            return false;
        }
    }

    if (g_once_runs != 1) {
        LOG_ERROR(LOG_SCOPE, "scenario join: the once initializer ran %d times", g_once_runs);
        return false;
    }
    if (g_join_tally != JOIN_WORKERS) {
        LOG_ERROR(LOG_SCOPE, "scenario join: rwlock-guarded tally is %llu, expected %d",
                  (unsigned long long)g_join_tally, JOIN_WORKERS);
        return false;
    }

    int status = 0;
    int wait_rc = waitpid((int)tids[0], &status, 0);
    if (wait_rc != -1 || errno != ECHILD) {
        LOG_ERROR(LOG_SCOPE, "scenario join: a joined tid is still waitable: %d", wait_rc);
        return false;
    }
    return true;
}

/* ---- detach: the thread exits through pthread_exit after the leader armed
 * it; waitpid on the detached tid must report the thread gone. */

static pthread_mutex_t g_detach_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_detach_cond = PTHREAD_COND_INITIALIZER;
static volatile int g_detach_armed;
static volatile int g_detach_done;

static void *detach_worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_detach_mutex);
    while (!g_detach_armed)
        pthread_cond_wait(&g_detach_cond, &g_detach_mutex);
    g_detach_done = 1;
    pthread_cond_signal(&g_detach_cond);
    pthread_mutex_unlock(&g_detach_mutex);

    pthread_exit((void *)(intptr_t)0x5A);
}

static bool scenario_detach(void)
{
    g_detach_armed = 0;
    g_detach_done = 0;

    pthread_t tid;
    int rc = pthread_create(&tid, NULL, detach_worker, NULL);
    if (rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario detach: pthread_create failed: %d", rc);
        return false;
    }

    rc = pthread_detach(tid);
    if (rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario detach: pthread_detach failed: %d", rc);
        pthread_mutex_lock(&g_detach_mutex);
        g_detach_armed = 1;
        pthread_cond_signal(&g_detach_cond);
        pthread_mutex_unlock(&g_detach_mutex);
        pthread_join(tid, NULL);
        return false;
    }

    pthread_mutex_lock(&g_detach_mutex);
    g_detach_armed = 1;
    pthread_cond_signal(&g_detach_cond);
    while (!g_detach_done)
        pthread_cond_wait(&g_detach_cond, &g_detach_mutex);
    pthread_mutex_unlock(&g_detach_mutex);

    int status = 0;
    int wait_rc = waitpid((int)tid, &status, 0);
    if (wait_rc != -1 || errno != ECHILD) {
        LOG_ERROR(LOG_SCOPE, "scenario detach: the detached tid is still waitable: %d", wait_rc);
        return false;
    }
    return true;
}

/* ---- tls: every thread owns its static TLS block. Workers run 5000
 * increments on a __thread counter and return the total through the exit
 * channel: a shared block would split the 20000 increments across the
 * returns instead of giving each thread its own 5000, and the leader's own
 * counter must still read zero. A __thread canary with a nonzero initial
 * value pins the block's placement against the link-time TPOFF - a block
 * shifted even a few bytes corrupts initialized variables. The control
 * block at fs:0 must self-identify, and pthread_self must read this
 * thread's tid out of it. Workers announce completion through the condvar
 * before returning, so a worker stuck on a broken fs base surfaces as a
 * timed-out handshake instead of a hang. */

static __thread uint32_t tls_counter;             /* zero in every thread */
static __thread uint32_t tls_canary = TLS_CANARY; /* nonzero template image */
/* Sizes .tdata to exactly one page: the user linker script aligns .tdata
 * to 4096, so the template ends ON a page boundary and the .tbss tail
 * (tls_counter) starts exactly there - the layout where an uncovered
 * .tbss leaves its VAs unmapped and thread creation fails with -12. The
 * canary and pad both sit in .tdata; the size accounts for the linker's
 * 16-byte alignment of the array after the 4-byte canary. The zero tail
 * reading zero in every worker is the regression pin. */
static __thread uint8_t tls_page_pad[4096 - 16] = {1};

static pthread_mutex_t g_tls_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_tls_cond = PTHREAD_COND_INITIALIZER;
static volatile int g_tls_completed;
/* Slot i is written only by worker i before its completion handshake and
 * read by the leader after the join, so no slot is ever shared. */
static pthread_t g_tls_self_seen[TLS_THREADS];
static int g_tls_tcb_bad[TLS_THREADS];
static int g_tls_canary_bad[TLS_THREADS];
static int g_tls_pad_bad[TLS_THREADS];

static void *tls_worker(void *arg)
{
    uintptr_t idx = (uintptr_t)arg;

    UniTcb *tcb;
    __asm__ __volatile__("movq %%fs:0x0, %0" : "=r"(tcb));
    g_tls_self_seen[idx] = pthread_self();
    g_tls_tcb_bad[idx] = (tcb->self != (uint64_t)(uintptr_t)tcb) || (tcb->tid != pthread_self());
    g_tls_canary_bad[idx] = (tls_canary != TLS_CANARY);
    g_tls_pad_bad[idx] = (tls_page_pad[0] != 1);

    for (uint32_t i = 0; i < TLS_INCS; i++)
        tls_counter++;

    pthread_mutex_lock(&g_tls_mutex);
    g_tls_completed++;
    pthread_cond_signal(&g_tls_cond);
    pthread_mutex_unlock(&g_tls_mutex);

    return (void *)(intptr_t)tls_counter;
}

static bool scenario_tls(void)
{
    g_tls_completed = 0;
    for (int i = 0; i < TLS_THREADS; i++) {
        g_tls_self_seen[i] = 0;
        g_tls_tcb_bad[i] = 0;
        g_tls_canary_bad[i] = 0;
        g_tls_pad_bad[i] = 0;
    }

    UniTcb *tcb;
    __asm__ __volatile__("movq %%fs:0x0, %0" : "=r"(tcb));
    if (tcb->self != (uint64_t)(uintptr_t)tcb) {
        LOG_ERROR(LOG_SCOPE, "scenario tls: the control block at fs:0 does not self-identify (self %llu, fs %llu)",
                  (unsigned long long)tcb->self, (unsigned long long)(uintptr_t)tcb);
        return false;
    }
    if (tcb->tid != pthread_self()) {
        LOG_ERROR(LOG_SCOPE, "scenario tls: control block tid %llu disagrees with pthread_self %llu",
                  (unsigned long long)tcb->tid, (unsigned long long)pthread_self());
        return false;
    }

    pthread_t tids[TLS_THREADS];
    for (int i = 0; i < TLS_THREADS; i++) {
        int rc = pthread_create(&tids[i], NULL, tls_worker, (void *)(uintptr_t)i);
        if (rc != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario tls: pthread_create %d failed: %d", i, rc);
            return false;
        }
    }

    pthread_mutex_lock(&g_tls_mutex);
    while (g_tls_completed < TLS_THREADS) {
        const struct timespec deadline = deadline_after_ms(HANDSHAKE_TIMEOUT_MS);
        int err = pthread_cond_timedwait(&g_tls_cond, &g_tls_mutex, &deadline);
        if (err == ETIMEDOUT)
            break; /* a full handshake deadline passed with no completion */
    }
    const bool completed = (g_tls_completed == TLS_THREADS);
    pthread_mutex_unlock(&g_tls_mutex);
    if (!completed) {
        LOG_ERROR(LOG_SCOPE, "scenario tls: only %d of %d workers completed their tls work", g_tls_completed,
                  TLS_THREADS);
        return false;
    }

    for (int i = 0; i < TLS_THREADS; i++) {
        void *retval = NULL;
        int rc = pthread_join(tids[i], &retval);
        if (rc != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario tls: worker %d join failed: %d", i, rc);
            return false;
        }
        if ((intptr_t)retval != TLS_INCS) {
            LOG_ERROR(LOG_SCOPE, "scenario tls: worker %d counted %lu, expected %d (its own 5000 increments)", i,
                      (unsigned long)(intptr_t)retval, TLS_INCS);
            return false;
        }
        if (g_tls_self_seen[i] != tids[i]) {
            LOG_ERROR(LOG_SCOPE, "scenario tls: worker %d saw pthread_self %llu, expected the created tid %llu", i,
                      (unsigned long long)g_tls_self_seen[i], (unsigned long long)tids[i]);
            return false;
        }
        if (g_tls_tcb_bad[i] != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario tls: worker %d's control block failed the self-identity contract", i);
            return false;
        }
        if (g_tls_canary_bad[i] != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario tls: worker %d's tls canary was not its initial value", i);
            return false;
        }
        if (g_tls_pad_bad[i] != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario tls: worker %d's page pad byte was not its initial value", i);
            return false;
        }
    }

    if (tls_canary != TLS_CANARY) {
        LOG_ERROR(LOG_SCOPE, "scenario tls: the main thread's canary is 0x%x, expected 0x%x", tls_canary, TLS_CANARY);
        return false;
    }
    if (tls_counter != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario tls: the main thread's counter moved: %u", tls_counter);
        return false;
    }
    return true;
}

/* ---- wavprobe: media_audio_probe checked against hand-packed WAV byte
 * streams. Headers are assembled with explicit little-endian packing helpers
 * (no struct casts over the buffer), so the scenario pins the byte contract
 * itself: RIFF/WAVE magic, the PCM fmt fields, the data-chunk scan, the
 * payload bounds check against file_size (a header window smaller than the
 * file must still probe), and out untouched on rejection. */

#define WAV_HEADER_BYTES 44
#define WAV_PAYLOAD_BYTES 2048
#define WAV_FILE_BYTES (WAV_HEADER_BYTES + WAV_PAYLOAD_BYTES)
#define WAV_STEREO_RATE 44100
#define WAV_MONO_RATE 22050

static void wav_put_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void wav_put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void wav_put_magic(uint8_t *p, const char magic[4])
{
    p[0] = (uint8_t)magic[0];
    p[1] = (uint8_t)magic[1];
    p[2] = (uint8_t)magic[2];
    p[3] = (uint8_t)magic[3];
}

/* Pack a canonical 44-byte PCM WAV header: 12-byte RIFF descriptor, 16-byte
 * fmt chunk, then the 8-byte data chunk header. The payload starts at byte
 * 44 and its contents never matter to the probe. */
static void wav_pack_header(uint8_t *buf, uint16_t format, uint16_t channels, uint32_t rate, uint16_t bits,
                            uint32_t data_bytes)
{
    wav_put_magic(buf + 0, "RIFF");
    wav_put_u32le(buf + 4, 36 + data_bytes);
    wav_put_magic(buf + 8, "WAVE");
    wav_put_magic(buf + 12, "fmt ");
    wav_put_u32le(buf + 16, 16);
    wav_put_u16le(buf + 20, format);
    wav_put_u16le(buf + 22, channels);
    wav_put_u32le(buf + 24, rate);
    wav_put_u32le(buf + 28, rate * (uint32_t)channels * ((uint32_t)bits / 8));
    wav_put_u16le(buf + 32, (uint16_t)((uint32_t)channels * ((uint32_t)bits / 8)));
    wav_put_u16le(buf + 34, bits);
    wav_put_magic(buf + 36, "data");
    wav_put_u32le(buf + 40, data_bytes);
}

/* Pack a fmt chunk at off (fmt_body may exceed the canonical 16 bytes);
 * returns the offset just past it. */
static uint32_t wav_pack_fmt(uint8_t *buf, uint32_t off, uint16_t channels, uint32_t rate, uint16_t fmt_body)
{
    wav_put_magic(buf + off, "fmt ");
    wav_put_u32le(buf + off + 4, fmt_body);
    wav_put_u16le(buf + off + 8, 1);
    wav_put_u16le(buf + off + 10, channels);
    wav_put_u32le(buf + off + 12, rate);
    wav_put_u32le(buf + off + 16, rate * (uint32_t)channels * 2);
    wav_put_u16le(buf + off + 20, (uint16_t)(channels * 2));
    wav_put_u16le(buf + off + 22, 16);
    if (fmt_body > 16)
        wav_put_u16le(buf + off + 24, 0); /* cbSize */
    return off + 8 + fmt_body;
}

/* Pack a data chunk header at off; returns the payload offset. */
static uint32_t wav_pack_data(uint8_t *buf, uint32_t off, uint32_t data_bytes)
{
    wav_put_magic(buf + off, "data");
    wav_put_u32le(buf + off + 4, data_bytes);
    return off + 8;
}

static bool wavprobe_check_accept(const char *name, const uint8_t *data, size_t size, uint64_t file_size,
                                  const struct media_audio_info *expect)
{
    struct media_audio_info info = {0};
    if (!media_audio_probe(data, size, file_size, &info)) {
        LOG_ERROR(LOG_SCOPE, "scenario wavprobe: %s was rejected", name);
        return false;
    }
    if (info.sample_rate != expect->sample_rate || info.channels != expect->channels ||
        info.bits_per_sample != expect->bits_per_sample || info.data_start != expect->data_start ||
        info.data_size != expect->data_size) {
        LOG_ERROR(LOG_SCOPE,
                  "scenario wavprobe: %s probed %u Hz, %u channels, %u bits, start %llu, size %llu; expected "
                  "%u Hz, %u channels, %u bits, start %llu, size %llu",
                  name, info.sample_rate, info.channels, info.bits_per_sample, (unsigned long long)info.data_start,
                  (unsigned long long)info.data_size, expect->sample_rate, expect->channels, expect->bits_per_sample,
                  (unsigned long long)expect->data_start, (unsigned long long)expect->data_size);
        return false;
    }
    return true;
}

/* Every reject case also pins the untouched-out contract: the probe must
 * never write the output structure on failure. */
static bool wavprobe_check_reject(const char *name, const uint8_t *data, size_t size, uint64_t file_size)
{
    struct media_audio_info info;
    info.sample_rate = 0xDEADBEEFu;
    info.channels = 0xDEADu;
    info.bits_per_sample = 0xBEEFu;
    info.data_start = 0xDEADBEEFull;
    info.data_size = 0xFEEDFACEull;
    if (media_audio_probe(data, size, file_size, &info)) {
        LOG_ERROR(LOG_SCOPE, "scenario wavprobe: %s was accepted", name);
        return false;
    }
    if (info.sample_rate != 0xDEADBEEFu || info.channels != 0xDEADu || info.bits_per_sample != 0xBEEFu ||
        info.data_start != 0xDEADBEEFull || info.data_size != 0xFEEDFACEull) {
        LOG_ERROR(LOG_SCOPE, "scenario wavprobe: %s rejected but wrote the output structure", name);
        return false;
    }
    return true;
}

static bool scenario_wavprobe(void)
{
    static uint8_t wav[WAV_FILE_BYTES];
    for (uint32_t i = 0; i < WAV_PAYLOAD_BYTES; i++)
        wav[WAV_HEADER_BYTES + i] = (uint8_t)i;

    /* valid stereo 44100 Hz 16-bit, payload 2048 */
    wav_pack_header(wav, 1, 2, WAV_STEREO_RATE, 16, WAV_PAYLOAD_BYTES);
    struct media_audio_info expect = {WAV_STEREO_RATE, 2, 16, WAV_HEADER_BYTES, WAV_PAYLOAD_BYTES};
    if (!wavprobe_check_accept("a stereo stream", wav, WAV_FILE_BYTES, WAV_FILE_BYTES, &expect))
        return false;

    /* 10-byte truncated buffer, file_size 10 */
    uint8_t tiny[10];
    for (int i = 0; i < 10; i++)
        tiny[i] = (uint8_t)('A' + i);
    wav_put_magic(tiny, "RIFF");
    if (!wavprobe_check_reject("a 10-byte buffer", tiny, 10, 10))
        return false;

    /* RIFF magic but WAVX instead of WAVE */
    wav_pack_header(wav, 1, 2, WAV_STEREO_RATE, 16, WAV_PAYLOAD_BYTES);
    wav_put_magic(wav + 8, "WAVX");
    if (!wavprobe_check_reject("a WAVX magic", wav, WAV_FILE_BYTES, WAV_FILE_BYTES))
        return false;

    /* fmt audio format code 3 (IEEE float) */
    wav_pack_header(wav, 3, 2, WAV_STEREO_RATE, 16, WAV_PAYLOAD_BYTES);
    if (!wavprobe_check_reject("a float format code", wav, WAV_FILE_BYTES, WAV_FILE_BYTES))
        return false;

    /* bits_per_sample 8 */
    wav_pack_header(wav, 1, 2, WAV_STEREO_RATE, 8, WAV_PAYLOAD_BYTES);
    if (!wavprobe_check_reject("8-bit samples", wav, WAV_FILE_BYTES, WAV_FILE_BYTES))
        return false;

    /* valid mono 22050 Hz, payload 1024 (payload ends exactly at EOF) */
    wav_pack_header(wav, 1, 1, WAV_MONO_RATE, 16, 1024);
    struct media_audio_info mono = {WAV_MONO_RATE, 1, 16, WAV_HEADER_BYTES, 1024};
    if (!wavprobe_check_accept("a mono stream", wav, WAV_HEADER_BYTES + 1024, WAV_HEADER_BYTES + 1024, &mono))
        return false;

    /* data_size = file_size, so the payload would run past EOF */
    wav_pack_header(wav, 1, 2, WAV_STEREO_RATE, 16, WAV_FILE_BYTES);
    if (!wavprobe_check_reject("an over-long payload", wav, WAV_FILE_BYTES, WAV_FILE_BYTES))
        return false;

    /* streaming contract: only a 64-byte header window while file_size stays
     * the full size - parsing reads stay in the window, the bounds check
     * uses the file size */
    wav_pack_header(wav, 1, 2, WAV_STEREO_RATE, 16, WAV_PAYLOAD_BYTES);
    if (!wavprobe_check_accept("a 64-byte header window", wav, 64, WAV_FILE_BYTES, &expect))
        return false;

    /* RIFF chunk walk: writers pad with JUNK/LIST chunks and extend the fmt
     * body, so fmt must not be assumed at offset 12 nor data right after it. */
    static uint8_t cw[128 + WAV_PAYLOAD_BYTES];
    for (uint32_t i = 0; i < sizeof(cw); i++)
        cw[i] = 0;
    struct media_audio_info cexpect;
    uint32_t ds;
    uint32_t off;

    /* JUNK(8) before fmt */
    wav_put_magic(cw, "RIFF");
    wav_put_magic(cw + 8, "WAVE");
    wav_put_magic(cw + 12, "JUNK");
    wav_put_u32le(cw + 16, 8);
    ds = wav_pack_data(cw, wav_pack_fmt(cw, 28, 2, WAV_STEREO_RATE, 16), WAV_PAYLOAD_BYTES);
    cexpect.sample_rate = WAV_STEREO_RATE;
    cexpect.channels = 2;
    cexpect.bits_per_sample = 16;
    cexpect.data_start = ds;
    cexpect.data_size = WAV_PAYLOAD_BYTES;
    if (!wavprobe_check_accept("a JUNK chunk before fmt", cw, ds + WAV_PAYLOAD_BYTES, ds + WAV_PAYLOAD_BYTES, &cexpect))
        return false;

    /* odd-sized JUNK(5) carries one pad byte before fmt */
    wav_put_magic(cw + 12, "JUNK");
    wav_put_u32le(cw + 16, 5);
    ds = wav_pack_data(cw, wav_pack_fmt(cw, 26, 2, WAV_STEREO_RATE, 16), WAV_PAYLOAD_BYTES);
    cexpect.data_start = ds;
    if (!wavprobe_check_accept("an odd-sized JUNK chunk", cw, ds + WAV_PAYLOAD_BYTES, ds + WAV_PAYLOAD_BYTES, &cexpect))
        return false;

    /* LIST(4) between fmt and data */
    wav_put_magic(cw + 12, "fmt ");
    off = wav_pack_fmt(cw, 12, 2, WAV_STEREO_RATE, 16);
    wav_put_magic(cw + off, "LIST");
    wav_put_u32le(cw + off + 4, 4);
    ds = wav_pack_data(cw, off + 12, WAV_PAYLOAD_BYTES);
    cexpect.data_start = ds;
    if (!wavprobe_check_accept("a LIST chunk after fmt", cw, ds + WAV_PAYLOAD_BYTES, ds + WAV_PAYLOAD_BYTES, &cexpect))
        return false;

    /* extended fmt body (18 bytes, cbSize 0) */
    ds = wav_pack_data(cw, wav_pack_fmt(cw, 12, 1, WAV_MONO_RATE, 18), 1024);
    cexpect.sample_rate = WAV_MONO_RATE;
    cexpect.channels = 1;
    cexpect.data_start = ds;
    cexpect.data_size = 1024;
    if (!wavprobe_check_accept("an extended fmt body", cw, ds + 1024, ds + 1024, &cexpect))
        return false;

    /* no fmt chunk at all: data alone must not probe */
    wav_put_magic(cw + 12, "data");
    wav_put_u32le(cw + 16, WAV_PAYLOAD_BYTES);
    if (!wavprobe_check_reject("a header without fmt", cw, 20 + WAV_PAYLOAD_BYTES, 20 + WAV_PAYLOAD_BYTES))
        return false;

    return true;
}

/* ---- procfs: live process and kernel state, positioned reads, dynamic
 * directories and descriptors that outlive their process. */

static ssize_t proc_read_path(const char *path, void *buffer, size_t capacity)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    size_t total = 0;
    while (total < capacity) {
        const ssize_t n = read(fd, (char *)buffer + total, capacity - total);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    return (ssize_t)total;
}

static bool proc_read_text(const char *path, char *buffer, size_t capacity)
{
    if (capacity == 0)
        return false;
    const ssize_t n = proc_read_path(path, buffer, capacity - 1);
    if (n < 0)
        return false;
    buffer[n] = '\0';
    return true;
}

static bool proc_blob_contains(const void *blob, size_t blob_size, const void *needle, size_t needle_size)
{
    if (needle_size == 0)
        return true;
    if (blob_size < needle_size)
        return false;
    for (size_t i = 0; i + needle_size <= blob_size; i++) {
        if (memcmp((const char *)blob + i, needle, needle_size) == 0)
            return true;
    }
    return false;
}

static bool proc_dir_has(const char *path, const char *name, int type)
{
    const int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return false;
    bool found = false;
    char buffer[4096];
    for (size_t guard = 0; guard < 4096 && !found; guard++) {
        const ssize_t bytes = getdents64(fd, buffer, sizeof(buffer));
        if (bytes <= 0)
            break;
        size_t offset = 0;
        while (offset + offsetof(struct dirent, d_name) + 1 <= (size_t)bytes) {
            const struct dirent *entry = (const struct dirent *)(buffer + offset);
            if (entry->d_reclen < offsetof(struct dirent, d_name) + 1 || offset + entry->d_reclen > (size_t)bytes) {
                close(fd);
                return false;
            }
            if (strcmp(entry->d_name, name) == 0 && (type == 0 || entry->d_type == type)) {
                found = true;
                break;
            }
            offset += entry->d_reclen;
        }
    }
    close(fd);
    return found;
}

static bool proc_mem_value(const char *text, const char *label, unsigned long long *value)
{
    const char *line = strstr(text, label);
    if (!line)
        return false;
    char *end = NULL;
    *value = strtoull(line + strlen(label), &end, 10);
    return end != line + strlen(label) && strncmp(end, " kB\n", 4) == 0;
}

static bool proc_uptime_value(const char *text, unsigned long long *uptime, unsigned long long *idle)
{
    char *end = NULL;
    const unsigned long long up_seconds = strtoull(text, &end, 10);
    if (end == text || *end++ != '.' || end[0] < '0' || end[0] > '9' || end[1] < '0' || end[1] > '9')
        return false;
    const unsigned long long up_fraction = (unsigned long long)(end[0] - '0') * 10 + (unsigned long long)(end[1] - '0');
    end += 2;
    if (*end++ != ' ')
        return false;
    const unsigned long long idle_seconds = strtoull(end, &end, 10);
    if (*end++ != '.' || end[0] < '0' || end[0] > '9' || end[1] < '0' || end[1] > '9')
        return false;
    const unsigned long long idle_fraction =
        (unsigned long long)(end[0] - '0') * 10 + (unsigned long long)(end[1] - '0');
    end += 2;
    if (*end != '\n')
        return false;
    *uptime = up_seconds * 100 + up_fraction;
    *idle = idle_seconds * 100 + idle_fraction;
    return true;
}

static bool scenario_proc_globals(void)
{
    char version[512];
    if (!proc_read_text("/proc/version", version, sizeof(version)) || strstr(version, "uniOS version ") == NULL ||
        strstr(version, "x86_64") == NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: bad version contents", 0);
        return false;
    }

    int fd = open("/proc/version", O_RDONLY);
    if (fd < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: version open failed, errno %d", errno);
        return false;
    }
    char piece[8] = {0};
    bool offsets_ok = lseek(fd, 3, SEEK_SET) == 3 && read(fd, piece, 5) == 5 && memcmp(piece, version + 3, 5) == 0 &&
                      lseek(fd, (off_t)strlen(version) + 4, SEEK_SET) >= 0 && read(fd, piece, sizeof(piece)) == 0;
    close(fd);
    if (!offsets_ok) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: positioned/short reads failed, errno %d", errno);
        return false;
    }

    fd = open("/proc/version", O_WRONLY);
    if (fd < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: write-open setup failed, errno %d", errno);
        return false;
    }
    errno = 0;
    const bool write_ok = write(fd, "x", 1) == -1 && errno == EROFS;
    close(fd);
    if (!write_ok) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: write was not refused with EROFS, errno %d", errno);
        return false;
    }

    char self_status[1024];
    char pid_status[1024];
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/status", getpid());
    if (!proc_read_text("/proc/self/status", self_status, sizeof(self_status)) ||
        !proc_read_text(path, pid_status, sizeof(pid_status)) || strcmp(self_status, pid_status) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: self and numeric status differ", 0);
        return false;
    }
    char pid_field[64];
    snprintf(pid_field, sizeof(pid_field), "Pid:\t%d\n", getpid());
    struct stat self_stat;
    if (strstr(self_status, pid_field) == NULL || stat("/proc/self", &self_stat) != 0 || !S_ISDIR(self_stat.st_mode)) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: status pid or self directory type is wrong", 0);
        return false;
    }

    static const char expected_cmdline[] = SELF_PATH;
    char cmdline[128];
    const ssize_t cmdline_size = proc_read_path("/proc/self/cmdline", cmdline, sizeof(cmdline));
    if (cmdline_size != (ssize_t)sizeof(expected_cmdline) ||
        memcmp(cmdline, expected_cmdline, sizeof(expected_cmdline)) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: cmdline does not match exec argv", 0);
        return false;
    }

    char meminfo[1024];
    struct MemInfo actual;
    unsigned long long total = 0, free_kb = 0, available = 0, used = 0;
    if (!proc_read_text("/proc/meminfo", meminfo, sizeof(meminfo)) || get_meminfo(&actual) != 0 ||
        !proc_mem_value(meminfo, "MemTotal:\t", &total) || !proc_mem_value(meminfo, "MemFree:\t", &free_kb) ||
        !proc_mem_value(meminfo, "MemAvailable:\t", &available) || !proc_mem_value(meminfo, "MemUsed:\t", &used) ||
        total != actual.total_kb || available != free_kb || total < free_kb || used != total - free_kb) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: meminfo values do not match PMM accounting", 0);
        return false;
    }

    char uptime[128];
    unsigned long long first_up = 0, first_idle = 0, second_up = 0, second_idle = 0;
    if (!proc_read_text("/proc/uptime", uptime, sizeof(uptime)) || !proc_uptime_value(uptime, &first_up, &first_idle))
        return false;
    sleep_ms(20);
    if (!proc_read_text("/proc/uptime", uptime, sizeof(uptime)) ||
        !proc_uptime_value(uptime, &second_up, &second_idle) || second_up < first_up) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: uptime is malformed or regressed", 0);
        return false;
    }

    char mounts[4096];
    const int64_t root_type = filesystem_type("/");
    const char *const root_mount = root_type == STATFS_UNIFS_MAGIC ? " / unifs "
                                   : root_type == STATFS_FAT_MAGIC ? " / fat32 "
                                                                   : NULL;
    if (!proc_read_text("/proc/mounts", mounts, sizeof(mounts)) || strstr(mounts, " /proc procfs ") == NULL ||
        strstr(mounts, " /dev devfs ") == NULL || !root_mount || strstr(mounts, root_mount) == NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: mounts does not describe mounted filesystems", 0);
        return false;
    }

    if (!proc_dir_has("/proc", "self", DT_DIR) || !proc_dir_has("/proc", "version", DT_REG) ||
        !proc_dir_has("/proc/self", "status", DT_REG) || !proc_dir_has("/proc/self", "cmdline", DT_REG) ||
        !proc_dir_has("/proc/self", "environ", DT_REG)) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: fixed directory entries are missing", 0);
        return false;
    }
    return true;
}

static bool scenario_proc_lifecycle(void)
{
    const pid_t pid = fork();
    if (pid < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: fork failed, errno %d", errno);
        return false;
    }
    if (pid == 0) {
        for (;;)
            pause();
    }

    bool ok = false;
    bool reaped = false;
    int stale_fd = -1;
    char path[128];
    char status[1024];
    char pid_name[32];
    char pid_field[64];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    snprintf(pid_name, sizeof(pid_name), "%d", pid);
    snprintf(pid_field, sizeof(pid_field), "Pid:\t%d\n", pid);

    stale_fd = open(path, O_RDONLY);
    if (stale_fd < 0 || read(stale_fd, status, sizeof(status) - 1) <= 0) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: live child status open/read failed, errno %d", errno);
        goto out;
    }
    if (lseek(stale_fd, 0, SEEK_SET) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: child status rewind failed", 0);
        goto out;
    }
    const ssize_t status_size = read(stale_fd, status, sizeof(status) - 1);
    if (status_size <= 0) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: child status reread failed", 0);
        goto out;
    }
    status[status_size] = '\0';
    if (strstr(status, pid_field) == NULL || !proc_dir_has("/proc", pid_name, DT_DIR) ||
        !proc_dir_has("/proc/self", "status", DT_REG)) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: dynamic child pid is absent", 0);
        goto out;
    }

    if (kill(pid, SIGKILL) != 0 || waitpid(pid, NULL, 0) != pid) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: child kill/reap failed, errno %d", errno);
        goto out;
    }
    reaped = true;

    errno = 0;
    if (lseek(stale_fd, 0, SEEK_SET) != 0 || read(stale_fd, status, sizeof(status)) != -1 || errno != ESRCH) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: stale descriptor did not return ESRCH, errno %d", errno);
        goto out;
    }
    errno = 0;
    int missing_fd = open(path, O_RDONLY);
    if (missing_fd >= 0 || errno != ENOENT) {
        if (missing_fd >= 0)
            close(missing_fd);
        LOG_ERROR(LOG_SCOPE, "scenario proc: reaped pid lookup did not return ENOENT, errno %d", errno);
        goto out;
    }
    if (proc_dir_has("/proc", pid_name, DT_DIR)) {
        LOG_ERROR(LOG_SCOPE, "scenario proc: reaped pid remains in root directory", 0);
        goto out;
    }
    ok = true;

out:
    if (!reaped) {
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, NULL, 0);
    }
    if (stale_fd >= 0)
        close(stale_fd);
    return ok;
}

static bool scenario_proc(void)
{
    return scenario_proc_globals() && scenario_proc_lifecycle();
}

/* ---- priv: a worker drops its forked thread group to a fixed nonzero uid.
 * The leader must observe the same uid, root cannot be regained, global
 * mutations answer -EPERM, and the separate parent process stays root. */

#define PRIVILEGE_TEST_UID 1000

struct PrivilegeDropResult
{
    int64_t setuid_result;
    uint64_t worker_uid;
};

static void *privilege_drop_worker(void *arg)
{
    struct PrivilegeDropResult *result = arg;
    result->setuid_result = (int64_t)syscall1(SYS_SETUID, PRIVILEGE_TEST_UID);
    result->worker_uid = syscall0(SYS_GETUID);
    return NULL;
}

static int privilege_child_checks(void)
{
    if (syscall0(SYS_GETUID) != 0)
        return 1;

    struct PrivilegeDropResult drop = {0};
    pthread_t worker;
    if (pthread_create(&worker, NULL, privilege_drop_worker, &drop) != 0)
        return 2;
    if (pthread_join(worker, NULL) != 0)
        return 3;
    if (drop.setuid_result != 0 || drop.worker_uid != PRIVILEGE_TEST_UID)
        return 4;
    if (syscall0(SYS_GETUID) != PRIVILEGE_TEST_UID)
        return 5;

    if ((int64_t)syscall1(SYS_SETUID, 0) != -EPERM)
        return 6;
    if ((int64_t)syscall1(SYS_SETUID, PRIVILEGE_TEST_UID + 1) != -EPERM)
        return 6;
    if (syscall0(SYS_GETUID) != PRIVILEGE_TEST_UID)
        return 7;

    /* Read-only queries remain available after the drop. */
    InputDeviceInfo devices[INPUT_MAX_DEVICES] = {0};
    const int64_t device_count =
        (int64_t)syscall2(SYS_INPUT_ENUM_DEVICES, (uint64_t)devices, (uint64_t)INPUT_MAX_DEVICES);
    if (device_count < 2)
        return 8;
    NetStatus net = {0};
    if ((int64_t)syscall1(SYS_NET_STATUS, (uint64_t)&net) != 0)
        return 9;
    const uint64_t epoch = syscall0(SYS_GET_UTC_EPOCH);
    if (epoch < 946684800ULL || epoch >= 4102444800ULL)
        return 10;

    if ((int64_t)syscall1(SYS_SET_TIME, epoch) != -EPERM)
        return 11;
    if ((int64_t)syscall1(SYS_SET_TIMEZONE, 0) != -EPERM)
        return 12;
    if ((int64_t)syscall0(SYS_NET_RENEW) != -EPERM)
        return 13;
    if ((int64_t)syscall1(SYS_INPUT_SET_POINTER_SPEED, 256) != -EPERM)
        return 14;
    if ((int64_t)syscall2(SYS_INPUT_SET_REPEAT_RATE, 500, 33) != -EPERM)
        return 15;
    if ((int64_t)syscall2(SYS_INPUT_SET_DEVICE_ENABLED, devices[0].id, devices[0].enabled) != -EPERM)
        return 16;
    if ((int64_t)syscall1(SYS_GUI_REGISTER_WM, 0) != -EPERM)
        return 17;

    /* Keep irreversible operations last: a missing check must fail the boot
     * rather than hide all the earlier mutation checks. */
    if ((int64_t)syscall0(SYS_REBOOT) != -EPERM)
        return 18;
    if ((int64_t)syscall0(SYS_POWEROFF) != -EPERM)
        return 19;
    return 0;
}

static bool scenario_privilege(void)
{
    if (syscall0(SYS_GETUID) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario priv: test parent did not start as root", 0);
        return false;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario priv: fork failed, errno %d", errno);
        return false;
    }
    if (pid == 0)
        _exit(privilege_child_checks());

    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != pid) {
        LOG_ERROR(LOG_SCOPE, "scenario priv: waitpid failed, errno %d", errno);
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, NULL, 0);
        return false;
    }

    const bool child_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!child_ok) {
        LOG_ERROR(LOG_SCOPE, "scenario priv: non-root child failed check %d (status %x)",
                  WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
    }
    if (syscall0(SYS_GETUID) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario priv: child changed the parent's uid", 0);
        return false;
    }
    return child_ok;
}

/* ---- exec: the process image is replaced with this binary started as
 * "renamed" with four arguments over a prepared environment. The new image
 * verifies argv, environ, the auxiliary vector, descriptor survival and the
 * demand-paged main stack, and encodes the first failure in its exit
 * status (0 is success). */

__attribute__((aligned(4096))) static volatile uint8_t exec_private_page[4096] = {0x5A};
__attribute__((aligned(4096))) static volatile uint8_t exec_bss_pages[8192];

__attribute__((noinline)) static uint8_t demand_exec_instruction_probe(uint8_t value)
{
    return value ^ 0xA5u;
}

/* Touches both ends of a 16 KiB frame at every level: 64 levels dig 1 MiB
 * into the main stack, far past what an eagerly mapped stack would hold.
 * The result is the sum of 2 * depth for depth 0..63 (modulo 256), so a
 * frame that was not really written and read back shows up. */
static uint8_t stack_probe(int depth)
{
    volatile uint8_t pad[16384];
    pad[0] = (uint8_t)depth;
    pad[sizeof(pad) - 1] = (uint8_t)depth;
    const uint8_t both_ends = (uint8_t)(pad[0] + pad[sizeof(pad) - 1]);
    if (depth == 0)
        return both_ends;
    return (uint8_t)(both_ends + stack_probe(depth - 1));
}

static int exec_image_check(int argc, char **argv)
{
    if (argc != 6)
        return 1;
    if (strcmp(argv[0], "renamed") != 0 || strcmp(argv[1], "a b") != 0 || strcmp(argv[2], "") != 0 ||
        strcmp(argv[3], "x'y\"z") != 0 || strcmp(argv[4], "\n") != 0)
        return 2;

    /* The environment as the parent left it: one entry added, one removed,
     * one inherited. */
    if (!getenv(EXEC_MARKER) || strcmp(getenv(EXEC_MARKER), "1") != 0)
        return 3;
    if (getenv("UNIOS-exec-removed") != NULL)
        return 4;
    const char *kept = getenv("UNIOS-exec-kept");
    if (!kept || strcmp(kept, "yes") != 0)
        return 5;

    /* Descriptors survive exec unless close-on-exec. Their numbers travel
     * in the environment. */
    const char *keep_text = getenv("UNIOS-exec-keep-fd");
    const char *drop_text = getenv("UNIOS-exec-drop-fd");
    if (!keep_text || !drop_text)
        return 6;
    if (fcntl(atoi(keep_text), F_GETFD) != 0)
        return 7;
    errno = 0;
    if (fcntl(atoi(drop_text), F_GETFD) != -1 || errno != EBADF)
        return 8;

    /* The auxiliary vector. */
    if (getauxval(AT_PAGESZ) != 4096 || getauxval(AT_PHENT) != sizeof(Elf64_Phdr))
        return 9;
    unsigned long phnum = getauxval(AT_PHNUM);
    const Elf64_Phdr *phdrs = (const Elf64_Phdr *)getauxval(AT_PHDR);
    if (phnum < 2 || phnum > 16 || !phdrs)
        return 10;
    bool entry_in_text = false;
    for (unsigned long i = 0; i < phnum; i++) {
        switch (phdrs[i].p_type) {
            case PT_LOAD:
            case PT_PHDR:
            case PT_TLS:
            case PT_NOTE:
            case PT_GNU_RELRO:
            case PT_GNU_STACK:
                break;
            default:
                return 11;
        }
        unsigned long entry = getauxval(AT_ENTRY);
        if (phdrs[i].p_type == PT_LOAD && (phdrs[i].p_flags & PF_X) && entry >= phdrs[i].p_vaddr &&
            entry < phdrs[i].p_vaddr + phdrs[i].p_memsz)
            entry_in_text = true;
    }
    if (!entry_in_text || getauxval(AT_EXECFN) == 0 ||
        strcmp((const char *)getauxval(AT_EXECFN), "threadtest.elf") != 0)
        return 12;
    const uint8_t *random_bytes = (const uint8_t *)getauxval(AT_RANDOM);
    if (!random_bytes)
        return 13;
    uint8_t seed = 0;
    for (size_t i = 0; i < 16; i++)
        seed |= random_bytes[i];
    if (seed == 0)
        return 14;

    /* Process group and session are inherited through fork and exec. Compare
     * them with the actual parent rather than assuming its numeric group id. */
    pid_t parent = getppid();
    pid_t pgrp = getpgrp();
    if (parent <= 0 || pgrp <= 0 || getpgid(0) != pgrp || getpgid(parent) != pgrp || getsid(0) != getsid(parent))
        return 16;
    errno = 0;
    if (kill(0, 0) != 0 || killpg(pgrp, 0) != 0 || kill(parent, 0) != 0)
        return 17;
    errno = 0;
    if (kill(-999999, 0) != -1 || errno != ESRCH || kill(999999, 0) != -1 || errno != ESRCH)
        return 18;
    /* Not a group leader, so this process may start a session of its own. */
    errno = 0;
    if (setsid() != getpid() || getsid(0) != getpid() || getpgrp() != getpid())
        return 19;
    if (kill(-pgrp, 0) != 0) // the parent still leads the old group
        return 20;

    static const char expected_cmdline[] = "renamed\0a b\0\0x'y\"z\0\n\0" EXEC_MARKER;
    char proc_cmdline[128];
    const ssize_t proc_cmdline_size = proc_read_path("/proc/self/cmdline", proc_cmdline, sizeof(proc_cmdline));
    if (proc_cmdline_size != (ssize_t)sizeof(expected_cmdline) ||
        memcmp(proc_cmdline, expected_cmdline, sizeof(expected_cmdline)) != 0)
        return 21;

    static const char kept_env[] = "UNIOS-exec-kept=yes";
    static const char marker_env[] = EXEC_MARKER "=1";
    static const char removed_env[] = "UNIOS-exec-removed=";
    char proc_environ[1024];
    const ssize_t proc_environ_size = proc_read_path("/proc/self/environ", proc_environ, sizeof(proc_environ));
    if (proc_environ_size < 0 ||
        !proc_blob_contains(proc_environ, (size_t)proc_environ_size, kept_env, sizeof(kept_env)) ||
        !proc_blob_contains(proc_environ, (size_t)proc_environ_size, marker_env, sizeof(marker_env)) ||
        proc_blob_contains(proc_environ, (size_t)proc_environ_size, removed_env, sizeof(removed_env) - 1))
        return 22;

    // These objects are page aligned and untouched before re-exec. The probe
    // forces instruction-fetch demand loading, the initialized page forces
    // private COW, and the BSS range must arrive as demand-zero pages.
    if (demand_exec_instruction_probe(0x3C) != 0x99)
        return 23;
    if (exec_private_page[0] != 0x5A || exec_private_page[4095] != 0)
        return 24;
    exec_private_page[0] = 0xA5;
    if (exec_private_page[0] != 0xA5)
        return 25;
    if (exec_bss_pages[0] != 0 || exec_bss_pages[4096] != 0 || exec_bss_pages[8191] != 0)
        return 26;
    exec_bss_pages[0] = 0x7E;
    exec_bss_pages[8191] = 0xE7;
    if (exec_bss_pages[0] != 0x7E || exec_bss_pages[8191] != 0xE7)
        return 27;

    return stack_probe(63) == 192 ? 0 : 15;
}

static bool coreutil_check(const char *label, char *const argv[], int want_status, const char *want_out,
                           const char *want_err, const char *stdin_path);
static bool coreutil_write_fixture(const char *path, const char *text);

static bool exec_error_matches(const char *path, int expected)
{
    char *const args[] = {(char *)path, NULL};
    errno = 0;
    return execv(path, args) == -1 && errno == expected;
}

static bool scenario_exec(void)
{
    const int64_t root_type = filesystem_type("/");
    if (root_type != STATFS_UNIFS_MAGIC && root_type != STATFS_FAT_MAGIC) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: could not identify the root filesystem", 0);
        return false;
    }

    /* A failed exec leaves the caller running with errno set. */
    char *args[] = {(char *)"threadtest", NULL};
    errno = 0;
    if (execv("/no/such/file", args) != -1 || errno != ENOENT) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: missing file not reported, errno %d", errno);
        return false;
    }
    errno = 0;
    if (execv("/bin", args) != -1 || errno != EACCES) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: directory not refused, errno %d", errno);
        return false;
    }
    // UNIFS refuses a data file before examining its format. FAT regular
    // files are executable, so the malformed contents are rejected instead.
    const int data_file_error = root_type == STATFS_UNIFS_MAGIC ? EACCES : ENOEXEC;
    errno = 0;
    if (execv("/etc/system.conf", args) != -1 || errno != data_file_error) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: a data file was executable, errno %d", errno);
        return false;
    }
    // A file with a program's header that is not a valid program is refused
    // once its format is examined.
    const int malformed = open("/exec-malformed.elf", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (malformed < 0 || write(malformed, "\177ELFgarbage", 12) != 12) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: could not write the malformed program, errno %d", errno);
        if (malformed >= 0)
            close(malformed);
        return false;
    }
    close(malformed);
    errno = 0;
    const int refused = execv("/exec-malformed.elf", args);
    const int refused_errno = errno;
    unlink("/exec-malformed.elf");
    if (refused != -1 || refused_errno != ENOEXEC) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: malformed program accepted, errno %d", refused_errno);
        return false;
    }

    bool scripts_ok = true;
    scripts_ok &= coreutil_write_fixture("/exec-script.uosh", "#!/bin/uosh\necho script:$0:$1:$2\n") &&
                  coreutil_check("shebang direct", (char *const[]){"/exec-script.uosh", "a b", "", NULL}, 0,
                                 "script:/exec-script.uosh:a b:\n", "", NULL);
    scripts_ok &= coreutil_write_fixture("/exec-echo-script", "#!/bin/echo optional arg\n") &&
                  coreutil_check("shebang optional argument", (char *const[]){"/exec-echo-script", "original", NULL}, 0,
                                 "optional arg /exec-echo-script original\n", "", NULL);
    scripts_ok &= coreutil_write_fixture("/bin/exec-uosh-script", "#!/bin/uosh\necho path:$0\n") &&
                  coreutil_check("shebang PATH", (char *const[]){"/bin/env", "exec-uosh-script", NULL}, 0,
                                 "path:/bin/exec-uosh-script\n", "", NULL);
    scripts_ok &= coreutil_write_fixture("/exec-nested-a", "#!/exec-nested-b\n") &&
                  coreutil_write_fixture("/exec-nested-b", "#!/bin/uosh\necho nested:$0\n") &&
                  coreutil_check("shebang nested", (char *const[]){"/exec-nested-a", NULL}, 0,
                                 "nested:/exec-nested-b\n", "", NULL);
    const bool fat_scripts = filesystem_type("/data") == STATFS_FAT_MAGIC;
    if (fat_scripts) {
        scripts_ok &= coreutil_write_fixture("/data/exec-fat-script", "#!/bin/uosh\necho fat:$0\n") &&
                      coreutil_check("shebang FAT", (char *const[]){"/data/exec-fat-script", NULL}, 0,
                                     "fat:/data/exec-fat-script\n", "", NULL);
    }
    setenv("UNIOS_SCRIPT_ENV", "yes", 1);
    scripts_ok &= coreutil_write_fixture("/exec-env-script", "#!/bin/uosh\necho env:$UNIOS_SCRIPT_ENV:$0:$1\n") &&
                  coreutil_check("shebang environment", (char *const[]){"/exec-env-script", "a b", NULL}, 0,
                                 "env:yes:/exec-env-script:a b\n", "", NULL);
    unsetenv("UNIOS_SCRIPT_ENV");

    scripts_ok &= coreutil_write_fixture("/exec-cycle-a", "#!/exec-cycle-b\n") &&
                  coreutil_write_fixture("/exec-cycle-b", "#!/exec-cycle-a\n") &&
                  exec_error_matches("/exec-cycle-a", ELOOP);
    scripts_ok &= coreutil_write_fixture("/exec-empty-interpreter", "#!\n") &&
                  exec_error_matches("/exec-empty-interpreter", ENOEXEC);
    scripts_ok &= coreutil_write_fixture("/exec-missing-interpreter", "#!/no/such/interpreter\n") &&
                  exec_error_matches("/exec-missing-interpreter", ENOENT);
    scripts_ok &= coreutil_write_fixture("/exec-denied-interpreter", "#!/etc/passwd\n") &&
                  exec_error_matches("/exec-denied-interpreter", data_file_error);
    if (fat_scripts) {
        scripts_ok &=
            coreutil_write_fixture("/data/exec-text", "plain text\n") && exec_error_matches("/data/exec-text", ENOEXEC);
    }
    {
        char long_header[256];
        memset(long_header, 'x', sizeof(long_header));
        memcpy(long_header, "#!", 2);
        scripts_ok &= coreutil_write_fixture("/exec-long-header", long_header) &&
                      exec_error_matches("/exec-long-header", ENOEXEC);
    }

    static const char *const script_paths[] = {
        "/exec-script.uosh", "/exec-echo-script",       "/bin/exec-uosh-script",     "/exec-nested-a",
        "/exec-nested-b",    "/data/exec-fat-script",   "/exec-env-script",          "/exec-cycle-a",
        "/exec-cycle-b",     "/exec-empty-interpreter", "/exec-missing-interpreter", "/exec-denied-interpreter",
        "/data/exec-text",   "/exec-long-header",
    };
    for (size_t i = 0; i < sizeof(script_paths) / sizeof(script_paths[0]); i++)
        unlink(script_paths[i]);
    if (!scripts_ok)
        return false;

    int keep_fd = open("/etc/system.conf", O_RDONLY);
    int drop_fd = open("/etc/system.conf", O_RDONLY | O_CLOEXEC);
    if (keep_fd < 0 || drop_fd < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: could not open test files, errno %d", errno);
        return false;
    }

    setenv("UNIOS-exec-kept", "yes", 1);
    setenv("UNIOS-exec-removed", "1", 1);
    unsetenv("UNIOS-exec-removed");
    setenv(EXEC_MARKER, "1", 1);
    char number[16];
    snprintf(number, sizeof(number), "%d", keep_fd);
    setenv("UNIOS-exec-keep-fd", number, 1);
    snprintf(number, sizeof(number), "%d", drop_fd);
    setenv("UNIOS-exec-drop-fd", number, 1);

    pid_t pid = fork();
    if (pid == 0) {
        execl(SELF_PATH, "renamed", "a b", "", "x'y\"z", "\n", EXEC_MARKER, (char *)NULL);
        _exit(99);
    }
    if (pid < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: fork failed, errno %d", errno);
        return false;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: the exec'd image died, status %d", status);
        return false;
    }
    if (WEXITSTATUS(status) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario exec: the exec'd image failed check %d", WEXITSTATUS(status));
        return false;
    }
    return true;
}

/* ---- zlib: the unmodified upstream example and minigzip executables. ---- */

static bool zlib_write_all(int fd, const void *data, size_t size)
{
    const uint8_t *bytes = data;
    size_t done = 0;
    while (done < size) {
        const ssize_t written = write(fd, bytes + done, size - done);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return false;
        done += (size_t)written;
    }
    return true;
}

static ssize_t zlib_read_some(int fd, void *data, size_t size)
{
    for (;;) {
        const ssize_t got = read(fd, data, size);
        if (got < 0 && errno == EINTR)
            continue;
        return got;
    }
}

static bool run_captured(const char *scenario, const char *path, char *const argv[], char *output, size_t capacity,
                         size_t *output_len)
{
    int descriptors[2];
    *output_len = 0;
    if (capacity == 0 || pipe(descriptors) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario %s: capture pipe for %s failed, errno %d", scenario, path, errno);
        return false;
    }

    const pid_t child = fork();
    if (child == 0) {
        close(descriptors[0]);
        if (dup2(descriptors[1], 1) < 0 || dup2(descriptors[1], 2) < 0)
            _exit(126);
        if (descriptors[1] > 2)
            close(descriptors[1]);
        execv(path, argv);
        _exit(127);
    }
    close(descriptors[1]);
    if (child < 0) {
        close(descriptors[0]);
        LOG_ERROR(LOG_SCOPE, "scenario %s: fork for %s failed, errno %d", scenario, path, errno);
        return false;
    }

    bool ok = true;
    bool overflow = false;
    size_t used = 0;
    for (;;) {
        uint8_t buffer[512];
        const ssize_t got = zlib_read_some(descriptors[0], buffer, sizeof(buffer));
        if (got < 0) {
            LOG_ERROR(LOG_SCOPE, "scenario %s: reading %s output failed, errno %d", scenario, path, errno);
            ok = false;
            break;
        }
        if (got == 0)
            break;
        const size_t available = capacity - 1 - used;
        const size_t copied = (size_t)got < available ? (size_t)got : available;
        memcpy(output + used, buffer, copied);
        used += copied;
        if (copied != (size_t)got)
            overflow = true;
    }
    close(descriptors[0]);
    output[used] = '\0';
    *output_len = used;

    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario %s: %s wait result %d, status %x", scenario, path, (int)waited, status);
        ok = false;
    }
    if (overflow) {
        LOG_ERROR(LOG_SCOPE, "scenario %s: %s output exceeded %u bytes", scenario, path, (unsigned int)(capacity - 1));
        ok = false;
    }
    return ok;
}

static bool zlib_write_file(const char *path, const void *data, size_t size)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return false;
    bool ok = zlib_write_all(fd, data, size);
    if (close(fd) != 0)
        ok = false;
    if (!ok)
        unlink(path);
    return ok;
}

static bool zlib_file_matches(const char *path, const void *expected, size_t expected_size)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    const uint8_t *expected_bytes = expected;
    size_t offset = 0;
    bool ok = true;
    for (;;) {
        uint8_t buffer[1024];
        const ssize_t got = zlib_read_some(fd, buffer, sizeof(buffer));
        if (got < 0 || (got > 0 && (offset + (size_t)got > expected_size ||
                                    memcmp(buffer, expected_bytes + offset, (size_t)got) != 0))) {
            ok = false;
            break;
        }
        if (got == 0)
            break;
        offset += (size_t)got;
    }
    if (close(fd) != 0)
        ok = false;
    return ok && offset == expected_size;
}

#ifdef DEBUG
static const char live_persistence_payload[] = "uniOS live persistence v1\n";
static const char live_persistence_root[] = "/live-persist.txt";
static const char live_persistence_data[] = "/data/Users/root/live-persist.txt";
static const char live_persistence_alias[] = "/Users/root/live-persist.txt";

static bool live_persistence_create_file(const char *path)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0755);
    if (fd < 0)
        return false;
    bool ok = zlib_write_all(fd, live_persistence_payload, sizeof(live_persistence_payload) - 1);
    if (close(fd) != 0)
        ok = false;
    return ok;
}

static bool live_persistence_alias_matches(void)
{
    struct stat direct;
    struct stat alias;
    return stat(live_persistence_data, &direct) == 0 && stat(live_persistence_alias, &alias) == 0 &&
           direct.st_dev == alias.st_dev && direct.st_ino == alias.st_ino &&
           zlib_file_matches(live_persistence_alias, live_persistence_payload, sizeof(live_persistence_payload) - 1);
}

static bool scenario_live_persistence(bool *active)
{
    *active = false;
    struct stat marker;
    if (stat("/LIVE.ROOT", &marker) != 0 || filesystem_type("/") != STATFS_FAT_MAGIC ||
        filesystem_type("/data") != STATFS_FAT_MAGIC)
        return true;
    *active = true;

    bool first_boot = false;
    bool ok = false;
    struct stat existing;
    const int existing_result = stat(live_persistence_root, &existing);
    if (existing_result != 0 && errno == ENOENT) {
        first_boot = true;
        const bool root_created = live_persistence_create_file(live_persistence_root);
        const bool data_created = live_persistence_create_file(live_persistence_data);
        const bool root_matches =
            zlib_file_matches(live_persistence_root, live_persistence_payload, sizeof(live_persistence_payload) - 1);
        const bool data_matches =
            zlib_file_matches(live_persistence_data, live_persistence_payload, sizeof(live_persistence_payload) - 1);
        const bool alias_matches = live_persistence_alias_matches();
        ok = root_created && data_created && root_matches && data_matches && alias_matches;
        if (!ok)
            LOG_ERROR(LOG_SCOPE, "live persistence create: root=%d data=%d root_read=%d data_read=%d alias=%d errno=%d",
                      root_created, data_created, root_matches, data_matches, alias_matches, errno);
    } else if (existing_result == 0) {
        const bool root_matches =
            zlib_file_matches(live_persistence_root, live_persistence_payload, sizeof(live_persistence_payload) - 1);
        const bool data_matches =
            zlib_file_matches(live_persistence_data, live_persistence_payload, sizeof(live_persistence_payload) - 1);
        const bool alias_matches = live_persistence_alias_matches();
        const bool root_removed = unlink(live_persistence_root) == 0;
        const bool data_removed = unlink(live_persistence_data) == 0;
        ok = root_matches && data_matches && alias_matches && root_removed && data_removed;
        if (!ok)
            LOG_ERROR(LOG_SCOPE,
                      "live persistence verify: root_read=%d data_read=%d alias=%d root_rm=%d data_rm=%d errno=%d",
                      root_matches, data_matches, alias_matches, root_removed, data_removed, errno);
    }

    // All helpers close their descriptors, including on failure. Publish a
    // result only after the close-checked payload and directory changes sync.
    sync();
    if (!ok) {
        LOG_ERROR(LOG_SCOPE, "live persistence: FAIL", 0);
        return false;
    }
    LOG_INFO(LOG_SCOPE, first_boot ? "live persistence: CREATED" : "live persistence: VERIFIED", 0);
    return true;
}
#endif

static bool scenario_zlib(void)
{
    static const char example_path[] = "/bin/zlib-example.elf";
    static const char minigzip_path[] = "/bin/minigzip.elf";
    static const char example_gz[] = "/zlib-example.gz";
    static const char roundtrip[] = "/zlib-roundtrip.bin";
    static const char roundtrip_gz[] = "/zlib-roundtrip.bin.gz";
    static const char host_gz[] = "/usr/share/zlib/host-fixture.gz";
    static const char host_expected[] = "/usr/share/zlib/host-fixture.expected";
    static uint8_t original[32769];
    static char output[16384];
    size_t output_len = 0;
    bool ok = false;

    unlink(example_gz);
    unlink(roundtrip);
    unlink(roundtrip_gz);

    char *example_args[] = {(char *)"example", (char *)example_gz, NULL};
    const bool example_ran = run_captured("zlib", example_path, example_args, output, sizeof(output), &output_len);
    LOG_INFO(LOG_SCOPE, "scenario zlib: upstream example output follows", 0);
    if (!zlib_write_all(1, output, output_len) || !example_ran)
        goto out;
    static const char *const expected_output[] = {
        "zlib version 1.3.1 = 0x1310, compile flags = 0x",
        "uncompress(): hello, hello!\n",
        "gzread(): hello, hello!\n",
        "gzgets() after gzseek:  hello!\n",
        "inflate(): hello, hello!\n",
        "large_inflate(): OK\n",
        "after inflateSync(): hello, hello!\n",
        "inflate with dictionary: hello, hello!\n",
    };
    const char *cursor = output;
    for (size_t i = 0; i < sizeof(expected_output) / sizeof(expected_output[0]); i++) {
        const char *found = strstr(cursor, expected_output[i]);
        if (!found) {
            LOG_ERROR(LOG_SCOPE, "scenario zlib: example output item %u is missing", (unsigned int)i);
            goto out;
        }
        cursor = found + strlen(expected_output[i]);
    }

    for (size_t i = 0; i < sizeof(original); i++)
        original[i] = (uint8_t)(i * 37u + i / 251u);
    if (!zlib_write_file(roundtrip, original, sizeof(original))) {
        LOG_ERROR(LOG_SCOPE, "scenario zlib: could not create roundtrip input, errno %d", errno);
        goto out;
    }
    char *compress_args[] = {(char *)"minigzip", (char *)"-9", (char *)roundtrip, NULL};
    if (!run_captured("zlib", minigzip_path, compress_args, output, sizeof(output), &output_len))
        goto out;
    char *decompress_args[] = {(char *)"minigzip", (char *)"-d", (char *)roundtrip_gz, NULL};
    if (!run_captured("zlib", minigzip_path, decompress_args, output, sizeof(output), &output_len) ||
        !zlib_file_matches(roundtrip, original, sizeof(original))) {
        LOG_ERROR(LOG_SCOPE, "scenario zlib: minigzip roundtrip differs, errno %d", errno);
        goto out;
    }

    char *fixture_args[] = {(char *)"minigzip", (char *)"-d", (char *)"-c", (char *)host_gz, NULL};
    if (!run_captured("zlib", minigzip_path, fixture_args, output, sizeof(output), &output_len) ||
        !zlib_file_matches(host_expected, output, output_len)) {
        LOG_ERROR(LOG_SCOPE, "scenario zlib: host gzip fixture differs (%u bytes), errno %d", (unsigned int)output_len,
                  errno);
        goto out;
    }
    ok = true;

out:
    unlink(example_gz);
    unlink(roundtrip);
    unlink(roundtrip_gz);
    return ok;
}

/* ---- dash: unmodified upstream shell, noninteractive commands and a file. */

static bool scenario_dash_job_control(void);

static bool scenario_dash(void)
{
    static const char dash[] = "/bin/dash.elf";
    static const char value_path[] = "/dash-value";
    static char output[16384];
    size_t output_len = 0;
    bool ok = false;
    unlink(value_path);

    char *builtins[] = {
        (char *)"dash",
        (char *)"-c",
        (char *)"echo builtin-ok; printf '%s:%d:%.4o:%.2f\\n' value 42 18 1.25; false; test $? -eq 1",
        NULL,
    };
    if (!run_captured("dash", dash, builtins, output, sizeof(output), &output_len) ||
        strcmp(output, "builtin-ok\nvalue:42:0022:1.25\n") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario dash: builtin output was: %s", output);
        goto out;
    }

    char *redirection[] = {
        (char *)"dash",
        (char *)"-c",
        (char *)"value=exported; export value; echo \"$value\" >/dash-value; "
                "/bin/dash.elf -c \"read got </dash-value; test \\\"\\$got\\\" = exported; echo child-\\$got-\\$?\"",
        NULL,
    };
    if (!run_captured("dash", dash, redirection, output, sizeof(output), &output_len) ||
        strcmp(output, "child-exported-0\n") != 0 || !zlib_file_matches(value_path, "exported\n", 9)) {
        LOG_ERROR(LOG_SCOPE, "scenario dash: redirection or external execution output was: %s", output);
        goto out;
    }

    char *statuses[] = {
        (char *)"dash",
        (char *)"-c",
        (char *)"false; test $? -eq 1; /bin/dash.elf -c \"exit 7\"; test $? -eq 7; "
                "/no/such/command; test $? -eq 127",
        NULL,
    };
    if (!run_captured("dash", dash, statuses, output, sizeof(output), &output_len))
        goto out;

    // Tilde expansion of another user's name reads the home directory that
    // libc's account lookup returns; an unknown name is left as written.
    char *homes[] = {(char *)"dash", (char *)"-c", (char *)"echo ~root; echo ~nosuchuser/x; cd ~root && pwd", NULL};
    if (!run_captured("dash", dash, homes, output, sizeof(output), &output_len) ||
        strcmp(output, "/Users/root\n~nosuchuser/x\n/Users/root\n") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario dash: tilde expansion output was: %s", output);
        goto out;
    }

    char *script[] = {(char *)"dash", (char *)"/usr/share/dash/runtime.sh", NULL};
    if (!run_captured("dash", dash, script, output, sizeof(output), &output_len) || !strstr(output, "real-script\n") ||
        !strstr(output, "permissions-ok\n") || !strstr(output, "0027\n") || !strstr(output, "script-external\n") ||
        !strstr(output, "script-done\n") || !strstr(output, "s\n")) {
        LOG_ERROR(LOG_SCOPE, "scenario dash: runtime script output was: %s", output);
        goto out;
    }
    ok = true;

out:
    unlink(value_path);
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario dash: final transcript was: %s", output);
    return ok;
}

/* ---- make: the staged GNU Make binary and its real runtime makefile. */

static const char make_fixture_dir[] = "/make-test";

static bool make_runtime_check(const char *target, const char *expected, char *output, size_t capacity)
{
    static const char make_path[] = "/bin/make.elf";
    static const char runtime_path[] = "/usr/share/make/runtime.mk";
    char *args[] = {
        (char *)"make",
        (char *)"-s",
        (char *)"--no-print-directory",
        (char *)"-f",
        (char *)runtime_path,
        (char *)"-C",
        (char *)make_fixture_dir,
        (char *)target,
        NULL,
    };
    size_t output_len = 0;
    output[0] = '\0';
    if (!run_captured("make", make_path, args, output, capacity, &output_len) || strcmp(output, expected) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario make: %s output was: %s", target, output);
        return false;
    }
    return true;
}

static bool scenario_make(void)
{
    static const char input_path[] = "/make-test/make-input.txt";
    static const char output_path[] = "/make-test/make-output.txt";
    static const char initial_recipe[] = "recipe-make-runtime-make-input.txt-make-output.txt\n";
    static char output[4096];
    struct stat input_info = {0};
    struct stat target_info = {0};
    bool ok = false;

    unlink(input_path);
    unlink(output_path);
    rmdir(make_fixture_dir);
    if (mkdir(make_fixture_dir, 0755) != 0 && errno != EEXIST) {
        LOG_ERROR(LOG_SCOPE, "scenario make: could not create the fixture directory, errno %d", errno);
        goto out;
    }

    // The fixture uses years-separated, whole-minute timestamps. This is
    // deterministic on the RAM root and fits FAT32's two-second resolution.
    if (!make_runtime_check("prepare", "", output, sizeof(output)) || stat(input_path, &input_info) != 0 ||
        stat(output_path, &target_info) != 0 || input_info.st_mtime <= target_info.st_mtime ||
        !zlib_file_matches(input_path, "make-runtime\n", sizeof("make-runtime\n") - 1) ||
        !zlib_file_matches(output_path, "stale\n", sizeof("stale\n") - 1)) {
        LOG_ERROR(LOG_SCOPE, "scenario make: prepare did not establish the initial timestamps and contents", 0);
        goto out;
    }

    if (!make_runtime_check("all", initial_recipe, output, sizeof(output)) ||
        !zlib_file_matches(output_path, "make-runtime\n", sizeof("make-runtime\n") - 1) ||
        stat(input_path, &input_info) != 0 || stat(output_path, &target_info) != 0 ||
        input_info.st_mtime != target_info.st_mtime) {
        LOG_ERROR(LOG_SCOPE,
                  "scenario make: initial build or cp -p failed: input mtime=%lld target mtime=%lld errno=%d",
                  (long long)input_info.st_mtime, (long long)target_info.st_mtime, errno);
        goto out;
    }
    const time_t initial_build_time = target_info.st_mtime;

    // Silent successful invocations have no output. Any repeated recipe would
    // print its automatic-variable line and fail this exact comparison.
    if (!make_runtime_check("all", "", output, sizeof(output)) ||
        !zlib_file_matches(output_path, "make-runtime\n", sizeof("make-runtime\n") - 1) ||
        stat(output_path, &target_info) != 0 || target_info.st_mtime != initial_build_time) {
        LOG_ERROR(LOG_SCOPE, "scenario make: an up-to-date target was rebuilt", 0);
        goto out;
    }

    if (!make_runtime_check("newer", "", output, sizeof(output)) ||
        !zlib_file_matches(input_path, "make-runtime-rebuilt\n", sizeof("make-runtime-rebuilt\n") - 1) ||
        !zlib_file_matches(output_path, "make-runtime\n", sizeof("make-runtime\n") - 1) ||
        stat(input_path, &input_info) != 0 || stat(output_path, &target_info) != 0 ||
        input_info.st_mtime <= target_info.st_mtime) {
        LOG_ERROR(LOG_SCOPE, "scenario make: the input update did not make the target out of date", 0);
        goto out;
    }

    if (!make_runtime_check("all", initial_recipe, output, sizeof(output)) ||
        !zlib_file_matches(output_path, "make-runtime-rebuilt\n", sizeof("make-runtime-rebuilt\n") - 1) ||
        stat(input_path, &input_info) != 0 || stat(output_path, &target_info) != 0 ||
        input_info.st_mtime != target_info.st_mtime) {
        LOG_ERROR(LOG_SCOPE, "scenario make: the changed input did not trigger exactly one rebuild", 0);
        goto out;
    }
    const time_t rebuild_time = target_info.st_mtime;

    if (!make_runtime_check("all", "", output, sizeof(output)) ||
        !zlib_file_matches(output_path, "make-runtime-rebuilt\n", sizeof("make-runtime-rebuilt\n") - 1) ||
        stat(output_path, &target_info) != 0 || target_info.st_mtime != rebuild_time) {
        LOG_ERROR(LOG_SCOPE, "scenario make: the rebuilt target was not up to date", 0);
        goto out;
    }
    ok = true;

out:
    unlink(input_path);
    unlink(output_path);
    rmdir(make_fixture_dir);
    return ok;
}

/* ---- coreutils: the native multi-call utilities under their own names. */

#define CU_ARGS(...)                                                                                                   \
    (char *const[])                                                                                                    \
    {                                                                                                                  \
        __VA_ARGS__, NULL                                                                                              \
    }

static const char *const coreutil_names[] = {
    "[",    "base64",  "basename", "cat",  "chmod", "chown", "clear", "cp",    "cut",  "date", "dd",
    "df",   "dirname", "du",       "echo", "env",   "false", "find",  "grep",  "head", "id",   "ln",
    "ls",   "mkdir",   "mv",       "pwd",  "rm",    "sed",   "seq",   "sleep", "sort", "tail", "tee",
    "test", "touch",   "tr",       "true", "uname", "uniq",  "wc",    "xargs",
};

// Reads a descriptor to its end into `buffer`.
static bool coreutil_read_all(int fd, char *buffer, size_t capacity)
{
    size_t used = 0;
    for (;;) {
        const ssize_t got = read(fd, buffer + used, capacity - 1 - used);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (got == 0)
            break;
        used += (size_t)got;
        if (used == capacity - 1) {
            char scratch[256];
            while (read(fd, scratch, sizeof(scratch)) > 0) {
            }
            break;
        }
    }
    buffer[used] = '\0';
    return true;
}

// Runs `argv` (argv[0] is the program) and compares its exit status, standard
// output and standard error with the expected ones. A NULL expectation is not
// checked; `stdin_path` redirects standard input from a file.
static bool coreutil_check(const char *label, char *const argv[], int want_status, const char *want_out,
                           const char *want_err, const char *stdin_path)
{
    int out_pipe[2];
    int err_pipe[2];
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario coreutils: %s: pipes failed, errno %d", label, errno);
        return false;
    }

    const pid_t child = fork();
    if (child == 0) {
        close(out_pipe[0]);
        close(err_pipe[0]);
        if (stdin_path) {
            const int input = open(stdin_path, O_RDONLY);
            if (input < 0 || dup2(input, STDIN_FILENO) < 0)
                _exit(126);
            close(input);
        }
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0 || dup2(err_pipe[1], STDERR_FILENO) < 0)
            _exit(126);
        close(out_pipe[1]);
        close(err_pipe[1]);
        execv(argv[0], argv);
        _exit(127);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);
    char out[4096];
    char err[1024];
    coreutil_read_all(out_pipe[0], out, sizeof(out));
    coreutil_read_all(err_pipe[0], err, sizeof(err));
    close(out_pipe[0]);
    close(err_pipe[0]);
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);

    const bool status_ok =
        want_status < 0 || (waited == child && WIFEXITED(status) && WEXITSTATUS(status) == want_status);
    const bool ok = status_ok && (!want_out || strcmp(out, want_out) == 0) && (!want_err || strcmp(err, want_err) == 0);
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario coreutils: %s: status %x out=[%s] err=[%s]", label, status, out, err);
    return ok;
}

// Joins two programs with a pipe and compares the reader's standard output.
static bool coreutil_pipeline(char *const left[], char *const right[], const char *want_out)
{
    int descriptors[2];
    int out_pipe[2];
    if (pipe(descriptors) != 0 || pipe(out_pipe) != 0)
        return false;
    const pid_t writer = fork();
    if (writer == 0) {
        close(descriptors[0]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        dup2(descriptors[1], STDOUT_FILENO);
        close(descriptors[1]);
        execv(left[0], left);
        _exit(127);
    }
    const pid_t reader = fork();
    if (reader == 0) {
        close(descriptors[1]);
        close(out_pipe[0]);
        dup2(descriptors[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(descriptors[0]);
        close(out_pipe[1]);
        execv(right[0], right);
        _exit(127);
    }
    close(descriptors[0]);
    close(descriptors[1]);
    close(out_pipe[1]);
    char out[4096];
    coreutil_read_all(out_pipe[0], out, sizeof(out));
    close(out_pipe[0]);
    int writer_status = 0;
    int reader_status = 0;
    waitpid(writer, &writer_status, 0);
    const pid_t waited = waitpid(reader, &reader_status, 0);
    const bool ok = waited == reader && WIFEXITED(writer_status) && WIFEXITED(reader_status) &&
                    WEXITSTATUS(writer_status) == 0 && WEXITSTATUS(reader_status) == 0 && strcmp(out, want_out) == 0;
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario coreutils: pipeline: writer %x reader %x out=[%s]", writer_status, reader_status,
                  out);
    return ok;
}

static bool coreutil_write_fixture(const char *path, const char *text)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return false;
    const size_t length = strlen(text);
    const bool ok = write(fd, text, length) == (ssize_t)length;
    close(fd);
    return ok;
}

// Independent of the file utilities under test: remove old fixtures and
// compare two files through their shared mappings.
static void coreutil_cleanup_tree(const char *path, unsigned int depth)
{
    struct stat info;
    if (depth > 12 || lstat(path, &info) != 0)
        return;
    if (!S_ISDIR(info.st_mode)) {
        unlink(path);
        return;
    }
    DIR *dir = opendir(path);
    if (!dir)
        return;
    for (;;) {
        struct dirent *entry = readdir(dir);
        if (!entry)
            break;
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[512];
        const int length = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
        if (length > 0 && (size_t)length < sizeof(child))
            coreutil_cleanup_tree(child, depth + 1);
    }
    closedir(dir);
    rmdir(path);
}

static bool coreutil_mode_is(const char *path, mode_t expected, const char *label)
{
    struct stat info = {0};
    if (stat(path, &info) != 0 || (info.st_mode & 07777) != expected) {
        LOG_ERROR(LOG_SCOPE, "scenario coreutils: %s: mode %o, expected %o (errno %d)", label, info.st_mode & 07777,
                  expected, errno);
        return false;
    }
    return true;
}

static bool scenario_coreutils(void)
{
    const int64_t root_type = filesystem_type("/");
    if (root_type != STATFS_UNIFS_MAGIC && root_type != STATFS_FAT_MAGIC) {
        LOG_ERROR(LOG_SCOPE, "scenario coreutils: could not identify the root filesystem", 0);
        return false;
    }
    const bool root_is_unifs = root_type == STATFS_UNIFS_MAGIC;
    const bool have_fat_data = filesystem_type("/data") == STATFS_FAT_MAGIC;

    static char fixture[] = "/cu-fixture.txt";
    static char utf8[] = "/cu-utf8.txt";
    static char tee_path[] = "/cu-tee.out";
    static char content[] = "alpha\nbeta\ngamma\ndelta\n";
    static char wide[] = "h\xc3\xa9llo\n";
    unlink(fixture);
    unlink(utf8);
    unlink(tee_path);

    bool ok = coreutil_write_fixture(fixture, content) && coreutil_write_fixture(utf8, wide);

    // Every command is its own program, and all of them are one program.
    struct stat first;
    bool sized = false;
    for (size_t i = 0; i < sizeof(coreutil_names) / sizeof(coreutil_names[0]); i++) {
        char path[32];
        snprintf(path, sizeof(path), "/bin/%s", coreutil_names[i]);
        struct stat info;
        if (access(path, X_OK) != 0 || stat(path, &info) != 0 || !S_ISREG(info.st_mode)) {
            LOG_ERROR(LOG_SCOPE, "scenario coreutils: %s is not an executable program", path);
            ok = false;
            continue;
        }
        if (sized && info.st_size != first.st_size) {
            LOG_ERROR(LOG_SCOPE, "scenario coreutils: %s is not the shared program", path);
            ok = false;
        }
        if (!sized) {
            first = info;
            sized = true;
        }
    }
    if (access("/bin/coreutils", X_OK) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario coreutils: %s is missing", "/bin/coreutils");
        ok = false;
    }

    // UNIFS data files have no execute bits. FAT regular files are 0755.
    {
        struct stat info = {0};
        const bool stat_ok = stat("/etc/passwd", &info) == 0 && S_ISREG(info.st_mode);
        const bool mode_ok = root_is_unifs ? (info.st_mode & 0111) == 0 : (info.st_mode & 07777) == 0755;
        const bool execute_ok = access("/etc/passwd", X_OK) == (root_is_unifs ? -1 : 0);
        if (!stat_ok || !mode_ok || !execute_ok) {
            LOG_ERROR(LOG_SCOPE, "scenario coreutils: /etc/passwd has the wrong mode or access (mode %o)",
                      info.st_mode);
            ok = false;
        }
    }

    ok &= coreutil_check("cat file", CU_ARGS("/bin/cat", fixture), 0, content, "", NULL);
    ok &= coreutil_check("cat repeated regular stdin", CU_ARGS("/bin/cat", "-", "-"), 0, content, "", fixture);
    {
        char doubled[128];
        snprintf(doubled, sizeof(doubled), "%s%s", content, content);
        ok &= coreutil_check("cat twice", CU_ARGS("/bin/cat", fixture, fixture), 0, doubled, "", NULL);
    }
    ok &= coreutil_check("cat missing", CU_ARGS("/bin/cat", "/cu-no-such-file"), 1, "",
                         "cat: /cu-no-such-file: No such file or directory\n", NULL);
    ok &= coreutil_check("cat bad option", CU_ARGS("/bin/cat", "-z"), 2, "",
                         "cat: illegal option -- z\nusage: cat [-u] [file ...]\n", NULL);
    ok &= coreutil_check("cat version", CU_ARGS("/bin/cat", "--version"), 0, "cat (uniOS coreutils) 1.0\n", "", NULL);
    ok &= coreutil_check("wc help", CU_ARGS("/bin/coreutils", "wc", "--help"), 0,
                         "usage: wc [-c | -m] [-lw] [file ...]\n\ncount lines, words and bytes\n", "", NULL);

    ok &= coreutil_check("echo", CU_ARGS("/bin/echo", "hello", "world"), 0, "hello world\n", "", NULL);
    ok &= coreutil_check("echo -n", CU_ARGS("/bin/echo", "-n", "hi"), 0, "hi", "", NULL);
    ok &= coreutil_check("true", (char *const[]){"/bin/true", NULL}, 0, "", "", NULL);
    ok &= coreutil_check("false", (char *const[]){"/bin/false", NULL}, 1, "", "", NULL);
    ok &= coreutil_check("clear", CU_ARGS("/bin/clear"), 0, "\x1b[2J\x1b[H", "", NULL);
    ok &= coreutil_check("clear --", CU_ARGS("/bin/clear", "--"), 0, "\x1b[2J\x1b[H", "", NULL);
    ok &= coreutil_check("clear help", CU_ARGS("/bin/clear", "--help"), 0,
                         "usage: clear\n\nclear the terminal screen\n", "", NULL);
    ok &= coreutil_check("clear version", CU_ARGS("/bin/clear", "--version"), 0, "clear (uniOS coreutils) 1.0\n", "",
                         NULL);

    ok &= coreutil_check("head -n", CU_ARGS("/bin/head", "-n", "2", fixture), 0, "alpha\nbeta\n", "", NULL);
    ok &= coreutil_check("head -2", CU_ARGS("/bin/head", "-2", fixture), 0, "alpha\nbeta\n", "", NULL);
    ok &= coreutil_check("head -c", CU_ARGS("/bin/head", "-c", "5", fixture), 0, "alpha", "", NULL);
    ok &= coreutil_check("head zero", CU_ARGS("/bin/head", "-n", "0", fixture), 0, "", "", NULL);
    ok &= coreutil_check("head past end", CU_ARGS("/bin/head", "-n", "99", fixture), 0, content, "", NULL);
    {
        char headers[512];
        snprintf(headers, sizeof(headers), "==> %s <==\n%s\n==> %s <==\n%s", fixture, content, fixture, content);
        ok &= coreutil_check("head headers", CU_ARGS("/bin/head", fixture, fixture), 0, headers, "", NULL);
    }

    ok &= coreutil_check("tail -n", CU_ARGS("/bin/tail", "-n", "2", fixture), 0, "gamma\ndelta\n", "", NULL);
    ok &= coreutil_check("tail -3", CU_ARGS("/bin/tail", "-3", fixture), 0, "beta\ngamma\ndelta\n", "", NULL);
    ok &= coreutil_check("tail -c", CU_ARGS("/bin/tail", "-c", "5", fixture), 0, "elta\n", "", NULL);
    ok &= coreutil_check("tail +3", CU_ARGS("/bin/tail", "-n", "+3", fixture), 0, "gamma\ndelta\n", "", NULL);
    ok &= coreutil_check("tail whole", CU_ARGS("/bin/tail", "-c", "99", fixture), 0, content, "", NULL);
    ok &= coreutil_check("tail none", CU_ARGS("/bin/tail", "-n", "0", fixture), 0, "", "", NULL);
    // Repeated '-' operands share one offset. head resumes after the lines it
    // emitted; tail consumed the whole regular input on its first operand.
    ok &= coreutil_check("head repeated regular stdin", CU_ARGS("/bin/head", "-n", "1", "-", "-"), 0,
                         "==> - <==\nalpha\n\n==> - <==\nbeta\n", "", fixture);
    ok &= coreutil_check("tail repeated regular stdin", CU_ARGS("/bin/tail", "-n", "1", "-", "-"), 0,
                         "==> - <==\ndelta\n\n==> - <==\n", "", fixture);

    ok &= coreutil_check("wc", CU_ARGS("/bin/wc", fixture), 0, "4 4 23 /cu-fixture.txt\n", "", NULL);
    ok &= coreutil_check("wc dash", CU_ARGS("/bin/wc", "-"), 0, "4 4 23 -\n", "", fixture);
    ok &= coreutil_check("wc -l", CU_ARGS("/bin/wc", "-l", fixture), 0, "4 /cu-fixture.txt\n", "", NULL);
    ok &= coreutil_check("wc -c", CU_ARGS("/bin/wc", "-c", utf8), 0, "7 /cu-utf8.txt\n", "", NULL);
    ok &= coreutil_check("wc -m", CU_ARGS("/bin/wc", "-m", utf8), 0, "6 /cu-utf8.txt\n", "", NULL);
    ok &= coreutil_check("wc total", CU_ARGS("/bin/wc", "-l", fixture, fixture), 0,
                         "4 /cu-fixture.txt\n4 /cu-fixture.txt\n8 total\n", "", NULL);

    ok &= coreutil_check("seq", CU_ARGS("/bin/seq", "3"), 0, "1\n2\n3\n", "", NULL);
    ok &= coreutil_check("seq range", CU_ARGS("/bin/seq", "2", "5"), 0, "2\n3\n4\n5\n", "", NULL);
    ok &= coreutil_check("seq down", CU_ARGS("/bin/seq", "10", "-2", "0"), 0, "10\n8\n6\n4\n2\n0\n", "", NULL);
    ok &= coreutil_check("seq fraction", CU_ARGS("/bin/seq", "0", "0.5", "1"), 0, "0.0\n0.5\n1.0\n", "", NULL);
    ok &= coreutil_check("seq -w", CU_ARGS("/bin/seq", "-w", "8", "10"), 0, "08\n09\n10\n", "", NULL);
    ok &= coreutil_check("seq -s", CU_ARGS("/bin/seq", "-s", ",", "1", "3"), 0, "1,2,3\n", "", NULL);
    ok &= coreutil_check("seq empty", CU_ARGS("/bin/seq", "5", "1"), 0, "", "", NULL);
    ok &= coreutil_check("seq zero step", CU_ARGS("/bin/seq", "1", "0", "5"), 1, "", "seq: increment cannot be zero\n",
                         NULL);
    ok &= coreutil_check("seq bad number", CU_ARGS("/bin/seq", "x"), 2, "", "seq: operand: 'x'\n", NULL);
    ok &= coreutil_check("seq infinity", CU_ARGS("/bin/seq", "inf"), 2, "", "seq: operand: 'inf'\n", NULL);
    ok &= coreutil_check("seq NaN", CU_ARGS("/bin/seq", "nan"), 2, "", "seq: operand: 'nan'\n", NULL);

    ok &= coreutil_check("basename suffix", CU_ARGS("/bin/basename", "/usr/lib/libc.so", ".so"), 0, "libc\n", "", NULL);
    ok &= coreutil_check("basename slash", CU_ARGS("/bin/basename", "/a/b/"), 0, "b\n", "", NULL);
    ok &= coreutil_check("basename root", CU_ARGS("/bin/basename", "/"), 0, "/\n", "", NULL);
    ok &= coreutil_check("basename file", CU_ARGS("/bin/basename", "a.txt", ".txt"), 0, "a\n", "", NULL);
    ok &= coreutil_check("basename --", CU_ARGS("/bin/basename", "--", "-dir/file"), 0, "file\n", "", NULL);
    ok &= coreutil_check("dirname", CU_ARGS("/bin/dirname", "/usr/bin"), 0, "/usr\n", "", NULL);
    ok &= coreutil_check("dirname relative", CU_ARGS("/bin/dirname", "usr"), 0, ".\n", "", NULL);
    ok &= coreutil_check("dirname many", CU_ARGS("/bin/dirname", "/a/b/", "/"), 0, "/a\n/\n", "", NULL);
    ok &= coreutil_check("dirname --", CU_ARGS("/bin/dirname", "--", "-dir/file"), 0, "-dir\n", "", NULL);

    ok &= coreutil_check("sleep bad", CU_ARGS("/bin/sleep", "x"), 2, "", "sleep: time interval: 'x'\n", NULL);
    ok &= coreutil_check("sleep infinity", CU_ARGS("/bin/sleep", "inf"), 2, "", "sleep: time interval: 'inf'\n", NULL);
    ok &= coreutil_check("sleep NaN", CU_ARGS("/bin/sleep", "nan"), 2, "", "sleep: time interval: 'nan'\n", NULL);
    {
        struct timespec before;
        struct timespec after;
        clock_gettime(CLOCK_MONOTONIC, &before);
        const bool slept = coreutil_check("sleep", CU_ARGS("/bin/sleep", "0.05"), 0, "", "", NULL);
        clock_gettime(CLOCK_MONOTONIC, &after);
        const int64_t elapsed_ms = (after.tv_sec - before.tv_sec) * 1000 + (after.tv_nsec - before.tv_nsec) / 1000000;
        if (slept && (elapsed_ms < 40 || elapsed_ms > 2000)) {
            LOG_ERROR(LOG_SCOPE, "scenario coreutils: sleep 0.05 took %lld ms", (long long)elapsed_ms);
            ok = false;
        }
        ok &= slept;
    }

    ok &= coreutil_check("tee", CU_ARGS("/bin/tee", tee_path), 0, content, "", fixture);
    ok &= zlib_file_matches(tee_path, content, strlen(content));
    ok &= coreutil_check("tee -a", CU_ARGS("/bin/tee", "-a", tee_path), 0, content, "", fixture);
    {
        char appended[128];
        snprintf(appended, sizeof(appended), "%s%s", content, content);
        ok &= zlib_file_matches(tee_path, appended, strlen(appended));
    }

    // A stream is handled the same way as a file, and utilities compose:
    // each pipeline stage is a separate program joined by a pipe.
    ok &= coreutil_check("cat stdin", (char *const[]){"/bin/cat", NULL}, 0, content, "", fixture);
    ok &= coreutil_check("tail stdin", CU_ARGS("/bin/tail", "-n", "1"), 0, "delta\n", "", fixture);
    ok &= coreutil_check("head stdin", CU_ARGS("/bin/head", "-n", "1"), 0, "alpha\n", "", fixture);
    ok &= coreutil_pipeline(CU_ARGS("/bin/echo", "a", "b", "c"), CU_ARGS("/bin/wc", "-w"), "3\n");
    ok &= coreutil_pipeline(CU_ARGS("/bin/seq", "5"), CU_ARGS("/bin/tail", "-n", "2"), "4\n5\n");
    ok &= coreutil_pipeline(CU_ARGS("/bin/seq", "1000"), CU_ARGS("/bin/head", "-n", "3"), "1\n2\n3\n");

    // dash finds the commands by name through the default PATH.
    ok &= coreutil_check("dash pipeline", CU_ARGS("/bin/dash.elf", "-c", "seq 5 | tail -n 2 | head -n 1"), 0, "4\n", "",
                         NULL);
    ok &= coreutil_check("dash chain", CU_ARGS("/bin/dash.elf", "-c", "basename /a/b/c; dirname x/y; seq -s ' ' 2 4"),
                         0, "c\nx\n2 3 4\n", "", NULL);

    static char fields[] = "/cu-fields.txt";
    static char plain[] = "/cu-plain.txt";
    static char cut_lines[] = "/cu-cut-lines.txt";
    static char small[] = "/cu-small.txt";
    static char letters[] = "/cu-letters.txt";
    static char space[] = "/cu-space.txt";
    static char upper[] = "/cu-upper.txt";
    static char digits[] = "/cu-digits.txt";
    static char encoded[] = "/cu-encoded.txt";
    static char encoded_one[] = "/cu-encoded-one.txt";
    static char bad64[] = "/cu-bad64.txt";
    static char bad64_one_bits[] = "/cu-bad64-one-bits.txt";
    static char bad64_two_bits[] = "/cu-bad64-two-bits.txt";
    ok &= coreutil_write_fixture(fields, "a:b:c\n") && coreutil_write_fixture(plain, "abc\n") &&
          coreutil_write_fixture(cut_lines, "\nabc\na:b:c\n::\n") && coreutil_write_fixture(small, "aabbaa\n") &&
          coreutil_write_fixture(letters, "a1") && coreutil_write_fixture(space, "a b\n") &&
          coreutil_write_fixture(upper, "AbC\n") && coreutil_write_fixture(digits, "a1b2\n") &&
          coreutil_write_fixture(encoded, "YWxwaGEKYmV0YQpnYW1tYQpkZWx0YQo=\n") &&
          coreutil_write_fixture(encoded_one, "YWxwaGEK\n") && coreutil_write_fixture(bad64, "A!") &&
          coreutil_write_fixture(bad64_one_bits, "YR==") && coreutil_write_fixture(bad64_two_bits, "YWJ=");

    ok &= coreutil_check("env -i", CU_ARGS("/bin/env", "-i"), 0, "", "", NULL);
    ok &= coreutil_check("env -i FOO=bar", CU_ARGS("/bin/env", "-i", "FOO=bar", "/bin/env"), 0, "FOO=bar\n", "", NULL);
    ok &= coreutil_check("env -u USER", CU_ARGS("/bin/env", "-u", "USER", "-i"), 0, "", "", NULL);
    ok &= coreutil_check("env runs utility", CU_ARGS("/bin/env", "-i", "/bin/echo", "hi"), 0, "hi\n", "", NULL);
    ok &= coreutil_check("env not found", CU_ARGS("/bin/env", "/no/such/cu"), 127, "",
                         "env: /no/such/cu: No such file or directory\n", NULL);

    ok &= coreutil_check("pwd", CU_ARGS("/bin/pwd"), 0, "/\n", "", NULL);
    ok &= coreutil_check("pwd -P", CU_ARGS("/bin/pwd", "-P"), 0, "/\n", "", NULL);
    ok &= coreutil_check("pwd extra operand", CU_ARGS("/bin/pwd", "x"), 2, "", "usage: pwd [-L|-P]\n", NULL);

    ok &= coreutil_check("test empty", CU_ARGS("/bin/test"), 1, "", "", NULL);
    ok &= coreutil_check("test x", CU_ARGS("/bin/test", "x"), 0, "", "", NULL);
    ok &= coreutil_check("test ! x", CU_ARGS("/bin/test", "!", "x"), 1, "", "", NULL);
    ok &= coreutil_check("test -f", CU_ARGS("/bin/test", "-f", "/etc/passwd"), 0, "", "", NULL);
    ok &= coreutil_check("test -d", CU_ARGS("/bin/test", "-d", "/etc/passwd"), 1, "", "", NULL);
    ok &= coreutil_check("test -d /etc", CU_ARGS("/bin/test", "-d", "/etc"), 0, "", "", NULL);
    ok &= coreutil_check("test -e missing", CU_ARGS("/bin/test", "-e", "/no/such/cu"), 1, "", "", NULL);
    ok &= coreutil_check("test -n", CU_ARGS("/bin/test", "-n", "abc"), 0, "", "", NULL);
    ok &= coreutil_check("test -z nonempty", CU_ARGS("/bin/test", "-z", "abc"), 1, "", "", NULL);
    ok &= coreutil_check("test -z empty", CU_ARGS("/bin/test", "-z", ""), 0, "", "", NULL);
    ok &= coreutil_check("test -x", CU_ARGS("/bin/test", "-x", "/etc/passwd"), root_is_unifs ? 1 : 0, "", "", NULL);
    ok &= coreutil_check("test -x program", CU_ARGS("/bin/test", "-x", "/bin/cat"), 0, "", "", NULL);
    ok &= coreutil_check("test -h", CU_ARGS("/bin/test", "-h", "/etc/passwd"), 1, "", "", NULL);
    ok &= coreutil_check("test eq", CU_ARGS("/bin/test", "1", "-eq", "1"), 0, "", "", NULL);
    ok &= coreutil_check("test lt", CU_ARGS("/bin/test", "1", "-lt", "2"), 0, "", "", NULL);
    ok &= coreutil_check("test signed lt", CU_ARGS("/bin/test", "-2", "-lt", "-1"), 0, "", "", NULL);
    ok &= coreutil_check("test not lt", CU_ARGS("/bin/test", "2", "-lt", "1"), 1, "", "", NULL);
    ok &= coreutil_check("test not integer", CU_ARGS("/bin/test", "abc", "-gt", "def"), 2, "", "", NULL);
    ok &= coreutil_check("test missing binary operand", CU_ARGS("/bin/test", "1", "-eq"), 2, "", "", NULL);
    ok &= coreutil_check("test =", CU_ARGS("/bin/test", "a", "=", "a"), 0, "", "", NULL);
    ok &= coreutil_check("test !=", CU_ARGS("/bin/test", "a", "=", "b"), 1, "", "", NULL);
    ok &= coreutil_check("test ! -f", CU_ARGS("/bin/test", "!", "-f", "/etc/passwd"), 1, "", "", NULL);
    ok &= coreutil_check("test ( )", CU_ARGS("/bin/test", "(", "-f", "/etc/passwd", ")"), 0, "", "", NULL);
    ok &= coreutil_check("test -a", CU_ARGS("/bin/test", "-f", "/etc/passwd", "-a", "-d", "/etc"), 0, "", "", NULL);
    ok &=
        coreutil_check("test -a false", CU_ARGS("/bin/test", "-f", "/no/such/cu", "-a", "-d", "/etc"), 1, "", "", NULL);
    ok &= coreutil_check("test -o", CU_ARGS("/bin/test", "-f", "/no/such/cu", "-o", "-f", "/etc/passwd"), 0, "", "",
                         NULL);
    ok &= coreutil_check("test and or", CU_ARGS("/bin/test", "1", "-eq", "2", "-o", "1", "-eq", "1"), 0, "", "", NULL);
    ok &= coreutil_check("test one option-shaped string", CU_ARGS("/bin/test", "-n"), 0, "", "", NULL);
    ok &= coreutil_check("test one negation-shaped string", CU_ARGS("/bin/test", "!"), 0, "", "", NULL);
    ok &= coreutil_check("test three argument parentheses", CU_ARGS("/bin/test", "(", "x", ")"), 0, "", "", NULL);

    ok &= coreutil_check("bracket x", CU_ARGS("/bin/[", "x", "]"), 0, "", "", NULL);
    ok &= coreutil_check("bracket ! x", CU_ARGS("/bin/[", "!", "x", "]"), 1, "", "", NULL);
    ok &= coreutil_check("bracket -f", CU_ARGS("/bin/[", "-f", "/etc/passwd", "]"), 0, "", "", NULL);
    ok &= coreutil_check("bracket missing", CU_ARGS("/bin/[", "x"), 2, "", "[: missing ']'\n", NULL);

    ok &= coreutil_check("cut -b2-4", CU_ARGS("/bin/cut", "-b2-4", fixture), 0, "lph\neta\namm\nelt\n", "", NULL);
    ok &= coreutil_check("cut -c3-", CU_ARGS("/bin/cut", "-c3-", fixture), 0, "pha\nta\nmma\nlta\n", "", NULL);
    ok &= coreutil_check("cut fields", CU_ARGS("/bin/cut", "-f2", "-d:", "-"), 0, "b\n", "", fields);
    ok &= coreutil_check("cut fields 1,3", CU_ARGS("/bin/cut", "-f1,3", "-d:", "-"), 0, "a:c\n", "", fields);
    ok &= coreutil_check("cut no delimiter kept", CU_ARGS("/bin/cut", "-f1", "-d:", "-"), 0, "abc\n", "", plain);
    ok &= coreutil_check("cut no delimiter suppressed", CU_ARGS("/bin/cut", "-s", "-f1", "-d:", "-"), 0, "", "", plain);
    ok &= coreutil_check("cut empty lines", CU_ARGS("/bin/cut", "-b1", cut_lines), 0, "\na\na\n:\n", "", NULL);
    ok &=
        coreutil_check("cut missing fields", CU_ARGS("/bin/cut", "-f4", "-d:", cut_lines), 0, "\nabc\n\n\n", "", NULL);
    ok &=
        coreutil_check("cut selected empty field", CU_ARGS("/bin/cut", "-sf2", "-d:", cut_lines), 0, "b\n\n", "", NULL);
    ok &= coreutil_check("cut unsorted bytes", CU_ARGS("/bin/cut", "-b3,1", plain), 0, "ac\n", "", NULL);
    ok &= coreutil_check("cut repeated byte", CU_ARGS("/bin/cut", "-b1,1", plain), 0, "a\n", "", NULL);
    ok &= coreutil_check("cut trailing comma", CU_ARGS("/bin/cut", "-b1,", plain), 2, "", "cut: invalid list: 1,\n",
                         NULL);
    ok &=
        coreutil_check("cut bare range", CU_ARGS("/bin/cut", "-b", "-", plain), 2, "", "cut: invalid list: -\n", NULL);

    ok &= coreutil_check("tr a b", CU_ARGS("/bin/tr", "a", "b"), 0, "blphb\nbetb\ngbmmb\ndeltb\n", "", fixture);
    ok &= coreutil_check("tr -d a", CU_ARGS("/bin/tr", "-d", "a"), 0, "lph\nbet\ngmm\ndelt\n", "", fixture);
    ok &= coreutil_check("tr A-Z a-z", CU_ARGS("/bin/tr", "A-Z", "a-z"), 0, "abc\n", "", upper);
    ok &= coreutil_check("tr -c a-z x", CU_ARGS("/bin/tr", "-c", "a-z", "x"), 0, "ax", "", letters);
    ok &= coreutil_check("tr -s a", CU_ARGS("/bin/tr", "-s", "a"), 0, "abba\n", "", small);
    ok &= coreutil_check("tr -s ab", CU_ARGS("/bin/tr", "-s", "ab"), 0, "aba\n", "", small);
    ok &= coreutil_check("tr translate then squeeze", CU_ARGS("/bin/tr", "-s", "a", "b"), 0, "b\n", "", small);
    ok &= coreutil_check("tr delete and squeeze", CU_ARGS("/bin/tr", "-ds", "a", "b"), 0, "b\n", "", small);
    ok &= coreutil_check("tr -d digits", CU_ARGS("/bin/tr", "-d", "[:digit:]"), 0, "ab\n", "", digits);
    ok &= coreutil_check("tr complement positions", CU_ARGS("/bin/tr", "-c", "\\000-\\057\\072-\\377", "abcdefghij"), 0,
                         "abbc\n", "", digits);
    ok &= coreutil_check("tr complement squeeze identity", CU_ARGS("/bin/tr", "-cs", "a"), 0, "aabaa\n", "", small);
    ok &= coreutil_check("tr padded set", CU_ARGS("/bin/tr", "abc", "[x*]"), 0, "xxx\n", "", plain);
    ok &= coreutil_check("tr trailing escape", CU_ARGS("/bin/tr", "\\", "x"), 2, "", "tr: invalid set: \\\n", NULL);
    ok &= coreutil_check("tr delete extra set", CU_ARGS("/bin/tr", "-d", "a", "b"), 2, "",
                         "usage: tr [-c|-C] [-d] [-s] string1 [string2]\n", NULL);
    ok &= coreutil_check("tr empty SET2", CU_ARGS("/bin/tr", "a", ""), 2, "",
                         "tr: SET2 cannot be empty when translation is required\n", plain);
    ok &= coreutil_check("tr space tab", CU_ARGS("/bin/tr", " ", "\t"), 0, "a\tb\n", "", space);

    ok &= coreutil_check("base64", CU_ARGS("/bin/base64", fixture), 0, "YWxwaGEKYmV0YQpnYW1tYQpkZWx0YQo=\n", "", NULL);
    ok &= coreutil_check("base64 -w8", CU_ARGS("/bin/base64", "-w", "8", fixture), 0,
                         "YWxwaGEK\nYmV0YQpn\nYW1tYQpk\nZWx0YQo=\n", "", NULL);
    ok &= coreutil_check("base64 -w5", CU_ARGS("/bin/base64", "-w5", plain), 0, "YWJjC\ng==\n", "", NULL);
    ok &= coreutil_check("base64 -w0", CU_ARGS("/bin/base64", "-w0", plain), 0, "YWJjCg==", "", NULL);
    ok &= coreutil_check("base64 -d one", CU_ARGS("/bin/base64", "-d", "-"), 0, "alpha\n", "", encoded_one);
    ok &= coreutil_check("base64 -d whole", CU_ARGS("/bin/base64", "-d", "-"), 0, content, "", encoded);
    ok &= coreutil_check("base64 bad", CU_ARGS("/bin/base64", "-d", "-"), 1, "", "base64: invalid input\n", bad64);
    ok &= coreutil_check("base64 one-byte padding bits", CU_ARGS("/bin/base64", "-d", "-"), 1, "",
                         "base64: invalid input\n", bad64_one_bits);
    ok &= coreutil_check("base64 two-byte padding bits", CU_ARGS("/bin/base64", "-d", "-"), 1, "",
                         "base64: invalid input\n", bad64_two_bits);

    coreutil_cleanup_tree("/cu-ls", 0);
    if (mkdir("/cu-ls", 0755) != 0 || mkdir("/cu-ls/sub", 0755) != 0 || !coreutil_write_fixture("/cu-ls/a", "abc\n") ||
        !coreutil_write_fixture("/cu-ls/b", "0123456789") || !coreutil_write_fixture("/cu-ls/.hidden", "")) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: could not create ls fixtures");
        ok = false;
    }
    const struct timespec ls_times[2] = {{946684800, 0}, {946684800, 0}};
    const struct timespec ls_new_times[2] = {{946684800, 0}, {946771200, 0}};
    ok &= utimensat(AT_FDCWD, "/cu-ls", ls_times, 0) == 0 && utimensat(AT_FDCWD, "/cu-ls/a", ls_times, 0) == 0 &&
          utimensat(AT_FDCWD, "/cu-ls/b", ls_new_times, 0) == 0;
    ok &= coreutil_check("ls help", CU_ARGS("/bin/ls", "--help"), 0,
                         "usage: ls [-aAdFlSrt] [file ...]\n\nlist directory contents\n", "", NULL);
    ok &= coreutil_check("ls -a", CU_ARGS("/bin/ls", "-a", "/cu-ls"), 0, ".\n..\n.hidden\na\nb\nsub\n", "", NULL);
    ok &= coreutil_check("ls -A", CU_ARGS("/bin/ls", "-A", "/cu-ls"), 0, ".hidden\na\nb\nsub\n", "", NULL);
    ok &= coreutil_check("ls -F", CU_ARGS("/bin/ls", "-F", "/cu-ls"), 0,
                         root_is_unifs ? "a\nb\nsub/\n" : "a*\nb*\nsub/\n", "", NULL);
    ok &= coreutil_check("ls -l", CU_ARGS("/bin/ls", "-l", "/cu-ls/a"), 0,
                         root_is_unifs ? "-rw-r--r-- 1 root root 4 Jan  1  2000 /cu-ls/a\n"
                                       : "-rwxr-xr-x 1 root root 4 Jan  1  2000 /cu-ls/a\n",
                         "", NULL);
    ok &= coreutil_check("ls -ld", CU_ARGS("/bin/ls", "-ld", "/cu-ls"), 0,
                         root_is_unifs ? "drwxr-xr-x 2 root root 0 Jan  1  2000 /cu-ls\n"
                                       : "drwxr-xr-x 1 root root 0 Jan  1  2000 /cu-ls\n",
                         "", NULL);
    ok &= coreutil_check("ls -S", CU_ARGS("/bin/ls", "-S", "/cu-ls"), 0, "b\na\nsub\n", "", NULL);
    ok &= coreutil_check("ls -tr", CU_ARGS("/bin/ls", "-tr", "/cu-ls"), 0, "a\nb\nsub\n", "", NULL);
    ok &= utimensat(AT_FDCWD, "/cu-ls", ls_new_times, 0) == 0 &&
          coreutil_check("ls -St", CU_ARGS("/bin/ls", "-St", "/cu-ls"), 0, "sub\nb\na\n", "", NULL) &&
          coreutil_check("ls -tS", CU_ARGS("/bin/ls", "-tS", "/cu-ls"), 0, "b\na\nsub\n", "", NULL) &&
          coreutil_check("ls -aA", CU_ARGS("/bin/ls", "-aA", "/cu-ls"), 0, ".hidden\na\nb\nsub\n", "", NULL) &&
          coreutil_check("ls -Aa", CU_ARGS("/bin/ls", "-Aa", "/cu-ls"), 0, ".\n..\n.hidden\na\nb\nsub\n", "", NULL);
    {
        char output[4096];
        size_t output_len = 0;
        char *args[] = {"/bin/ls", "-la", "/cu-ls", NULL};
        ok &= run_captured("ls -la", args[0], args, output, sizeof(output), &output_len) &&
              strncmp(output, "total 2\n", 8) == 0 && strstr(output, ".hidden") != NULL;
    }
    ok &= coreutil_check("ls missing", CU_ARGS("/bin/ls", "/cu-no-such-file"), 1, "",
                         "ls: /cu-no-such-file: No such file or directory\n", NULL);
    coreutil_cleanup_tree("/cu-ls", 0);

    struct SystemProfile uname_profile;
    if (get_sysinfo(&uname_profile) == 0) {
        char expected[512];
        snprintf(expected, sizeof(expected), "%s\n", uname_profile.kernel_commit);
        ok &= coreutil_check("uname -r", CU_ARGS("/bin/uname", "-r"), 0, expected, "", NULL);
        snprintf(expected, sizeof(expected), "uniOS unios %s %s x86_64 x86_64 uniOS\n", uname_profile.kernel_commit,
                 uname_profile.kernel_build_debug ? "debug" : "release");
        ok &= coreutil_check("uname -a", CU_ARGS("/bin/uname", "-a"), 0, expected, "", NULL);
        ok &= coreutil_check("uname -am", CU_ARGS("/bin/uname", "-am"), 0, expected, "", NULL);
    } else {
        ok = false;
    }
    ok &= coreutil_check("uname -m", CU_ARGS("/bin/uname", "-m"), 0, "x86_64\n", "", NULL);

    ok &= coreutil_check("id", CU_ARGS("/bin/id"), 0, "uid=0(root) gid=0(root) groups=0(root)\n", "", NULL);
    ok &=
        coreutil_check("id root", CU_ARGS("/bin/id", "root"), 0, "uid=0(root) gid=0(root) groups=0(root)\n", "", NULL);
    ok &= coreutil_check("id -u", CU_ARGS("/bin/id", "-u"), 0, "0\n", "", NULL);
    ok &= coreutil_check("id -un", CU_ARGS("/bin/id", "-un"), 0, "root\n", "", NULL);
    ok &= coreutil_check("id -g", CU_ARGS("/bin/id", "-g"), 0, "0\n", "", NULL);
    ok &= coreutil_check("id -gn", CU_ARGS("/bin/id", "-gn"), 0, "root\n", "", NULL);
    ok &= coreutil_check("id -G", CU_ARGS("/bin/id", "-G"), 0, "0\n", "", NULL);
    ok &= coreutil_check("id -Gn", CU_ARGS("/bin/id", "-Gn"), 0, "root\n", "", NULL);
    ok &= coreutil_check("id unknown", CU_ARGS("/bin/id", "cu-no-user"), 1, "", "id: cu-no-user: no such user\n", NULL);

    struct statfs root_capacity;
    if (statfs("/", &root_capacity) != 0 || root_capacity.f_bsize <= 0 ||
        (root_is_unifs ? root_capacity.f_blocks != 0 : root_capacity.f_blocks == 0)) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: root statfs capacity is wrong");
        ok = false;
    }
    if (root_is_unifs) {
        char output[4096];
        size_t output_len = 0;
        char *args[] = {"/bin/df", "/", NULL};
        ok &= run_captured("df root", args[0], args, output, sizeof(output), &output_len) &&
              strstr(output, "unifs") != NULL && strstr(output, "0% /") != NULL;
    }
    if (have_fat_data) {
        struct statfs data_capacity;
        char output[4096];
        size_t output_len = 0;
        char *args[] = {"/bin/df", "/data", NULL};
        ok &= statfs("/data", &data_capacity) == 0 && data_capacity.f_bsize > 0 && data_capacity.f_blocks > 0 &&
              data_capacity.f_bavail <= data_capacity.f_blocks &&
              run_captured("df data", args[0], args, output, sizeof(output), &output_len) &&
              strstr(output, "/data") != NULL;
    }

    ok &= coreutil_check("date literal", CU_ARGS("/bin/date", "-u", "+literal"), 0, "literal\n", "", NULL);
    ok &= coreutil_check("date empty format", CU_ARGS("/bin/date", "-u", "+"), 0, "\n", "", NULL);
    {
        const time_t now = time(NULL);
        struct tm broken;
        char expected[16];
        gmtime_r(&now, &broken);
        const size_t length = strftime(expected, sizeof(expected), "%Y", &broken);
        expected[length] = '\n';
        expected[length + 1] = '\0';
        ok &= coreutil_check("date year", CU_ARGS("/bin/date", "-u", "+%Y"), 0, expected, "", NULL);

        char output[4096];
        size_t output_len = 0;
        char *epoch_args[] = {"/bin/date", "-u", "+%s", NULL};
        const time_t before = time(NULL);
        const bool ran = run_captured("date epoch", epoch_args[0], epoch_args, output, sizeof(output), &output_len);
        const time_t after = time(NULL);
        char *end = NULL;
        const long long epoch = strtoll(output, &end, 10);
        ok &= ran && epoch >= (long long)before && epoch <= (long long)after && end && strcmp(end, "\n") == 0;

        char *utc_args[] = {"/bin/date", "-u", NULL};
        output_len = 0;
        ok &= run_captured("date UTC", utc_args[0], utc_args, output, sizeof(output), &output_len) &&
              strstr(output, " UTC ") != NULL;
    }
    ok &= coreutil_check("date operand", CU_ARGS("/bin/date", "tomorrow"), 2, "", "usage: date [-u] [+format]\n", NULL);

    coreutil_cleanup_tree("/cu-attrs", 0);
    coreutil_cleanup_tree("/data/cu-attrs-file", 0);
    if (mkdir("/cu-attrs", 0755) != 0 || mkdir("/cu-attrs/tree", 0755) != 0 || mkdir("/cu-attrs/mode-dir", 0755) != 0 ||
        !coreutil_write_fixture("/cu-attrs/existing", "keep\n") ||
        !coreutil_write_fixture("/cu-attrs/file", "mode\n") ||
        !coreutil_write_fixture("/cu-attrs/tree/plain", "plain\n")) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: could not create attribute fixtures");
        ok = false;
    }
    struct stat attr;
    ok &= coreutil_check("touch create", CU_ARGS("/bin/touch", "/cu-attrs/new"), 0, "", "", NULL) &&
          stat("/cu-attrs/new", &attr) == 0 && attr.st_size == 0;
    ok &= coreutil_check("touch existing", CU_ARGS("/bin/touch", "/cu-attrs/existing"), 0, "", "", NULL) &&
          zlib_file_matches("/cu-attrs/existing", "keep\n", 5);
    if (root_is_unifs) {
        struct tm epoch_tm = {.tm_year = 100, .tm_mon = 0, .tm_mday = 1, .tm_isdst = -1};
        const time_t epoch_expected = mktime(&epoch_tm);
        ok &= coreutil_check("touch -t", CU_ARGS("/bin/touch", "-t", "200001010000.00", "/cu-attrs/timestamp"), 0, "",
                             "", NULL) &&
              stat("/cu-attrs/timestamp", &attr) == 0 && attr.st_atime == epoch_expected &&
              attr.st_mtime == epoch_expected;
        struct tm touch_tm = {
            .tm_year = 101, .tm_mon = 1, .tm_mday = 3, .tm_hour = 4, .tm_min = 5, .tm_sec = 6, .tm_isdst = -1};
        const time_t touch_expected = mktime(&touch_tm);
        ok &= coreutil_check("touch -a", CU_ARGS("/bin/touch", "-a", "-t", "200102030405.06", "/cu-attrs/timestamp"), 0,
                             "", "", NULL) &&
              stat("/cu-attrs/timestamp", &attr) == 0 && attr.st_atime == touch_expected &&
              attr.st_mtime == epoch_expected;
        ok &= coreutil_check("touch -m -r",
                             CU_ARGS("/bin/touch", "-m", "-r", "/cu-attrs/timestamp", "/cu-attrs/existing"), 0, "", "",
                             NULL) &&
              stat("/cu-attrs/existing", &attr) == 0 && attr.st_mtime == epoch_expected;
    }
    ok &= coreutil_check("touch -c missing", CU_ARGS("/bin/touch", "-c", "/cu-attrs/missing"), 1, "",
                         "touch: /cu-attrs/missing: No such file or directory\n", NULL);
    ok &= coreutil_check("touch invalid date", CU_ARGS("/bin/touch", "-t", "202302300000", "/cu-attrs/bad"), 2, "",
                         "touch: invalid date format: 202302300000\n", NULL);
    if (root_is_unifs) {
        ok &= coreutil_check("chmod octal", CU_ARGS("/bin/chmod", "0600", "/cu-attrs/mode-dir"), 0, "", "", NULL) &&
              coreutil_mode_is("/cu-attrs/mode-dir", 0600, "chmod octal");
        ok &= coreutil_check("chmod u+x", CU_ARGS("/bin/chmod", "u+x", "/cu-attrs/mode-dir"), 0, "", "", NULL) &&
              coreutil_mode_is("/cu-attrs/mode-dir", 0700, "chmod u+x");
        ok &= coreutil_check("chmod g+w", CU_ARGS("/bin/chmod", "g+w", "/cu-attrs/mode-dir"), 0, "", "", NULL) &&
              coreutil_mode_is("/cu-attrs/mode-dir", 0720, "chmod g+w");
        ok &= coreutil_check("chmod a+r", CU_ARGS("/bin/chmod", "a+r", "/cu-attrs/mode-dir"), 0, "", "", NULL) &&
              coreutil_mode_is("/cu-attrs/mode-dir", 0764, "chmod a+r");
        ok &= coreutil_check("chmod u=rw", CU_ARGS("/bin/chmod", "u=rw", "/cu-attrs/mode-dir"), 0, "", "", NULL) &&
              coreutil_mode_is("/cu-attrs/mode-dir", 0664, "chmod u=rw");
        ok &= coreutil_check("chmod clear", CU_ARGS("/bin/chmod", "a=", "/cu-attrs/mode-dir"), 0, "", "", NULL) &&
              coreutil_mode_is("/cu-attrs/mode-dir", 0, "chmod clear");
        ok &= coreutil_check("chmod restore", CU_ARGS("/bin/chmod", "0644", "/cu-attrs/mode-dir"), 0, "", "", NULL);
        ok &= coreutil_check("chmod invalid", CU_ARGS("/bin/chmod", "u+rwq", "/cu-attrs/mode-dir"), 2, "",
                             "chmod: invalid mode: u+rwq\n", NULL) &&
              coreutil_mode_is("/cu-attrs/mode-dir", 0644, "chmod final mode");
        ok &= coreutil_check("chmod recursive X", CU_ARGS("/bin/chmod", "-R", "a+X", "/cu-attrs/tree"), 0, "", "",
                             NULL) &&
              coreutil_mode_is("/cu-attrs/tree/plain", 0644, "chmod plain file");
        ok &= coreutil_check("chmod content-derived mode", CU_ARGS("/bin/chmod", "-R", "a+x", "/cu-attrs/tree"), 1, "",
                             "chmod: /cu-attrs/tree/plain: Operation not permitted\n", NULL) &&
              coreutil_mode_is("/cu-attrs/tree/plain", 0644, "chmod plain file");
    }
    ok &= coreutil_check("chown root", CU_ARGS("/bin/chown", "root:root", "/cu-attrs/file"), 0, "", "", NULL) &&
          stat("/cu-attrs/file", &attr) == 0 && attr.st_uid == 0 && attr.st_gid == 0;
    ok &= coreutil_check("chown numeric root", CU_ARGS("/bin/chown", "0:0", "/cu-attrs/file"), 0, "", "", NULL);
    ok &= coreutil_check("chown other user", CU_ARGS("/bin/chown", "1:0", "/cu-attrs/file"), 1, "",
                         "chown: /cu-attrs/file: Operation not permitted\n", NULL);
    ok &= coreutil_check("chown other group", CU_ARGS("/bin/chown", "root:1", "/cu-attrs/file"), 1, "",
                         "chown: /cu-attrs/file: Operation not permitted\n", NULL);
    ok &= coreutil_check("chown invalid user", CU_ARGS("/bin/chown", "cu-no-user", "/cu-attrs/file"), 2, "",
                         "chown: invalid user: cu-no-user\n", NULL);
    ok &=
        coreutil_check("chown recursive", CU_ARGS("/bin/chown", "-R", "root:root", "/cu-attrs/tree"), 0, "", "", NULL);
    if (have_fat_data) {
        ok &= coreutil_write_fixture("/data/cu-attrs-file", "fat\n") &&
              coreutil_check("chmod FAT refused", CU_ARGS("/bin/chmod", "0644", "/data/cu-attrs-file"), 1, "",
                             "chmod: /data/cu-attrs-file: Operation not permitted\n", NULL) &&
              coreutil_check("chmod FAT read-only", CU_ARGS("/bin/chmod", "0555", "/data/cu-attrs-file"), 0, "", "",
                             NULL) &&
              coreutil_check("chown FAT root", CU_ARGS("/bin/chown", "root", "/data/cu-attrs-file"), 0, "", "", NULL) &&
              stat("/data/cu-attrs-file", &attr) == 0 && (attr.st_mode & 07777) == 0555;
    }
    coreutil_cleanup_tree("/cu-attrs", 0);
    coreutil_cleanup_tree("/data/cu-attrs-file", 0);

    coreutil_cleanup_tree("/cu-links", 0);
    coreutil_cleanup_tree("/data/cu-links", 0);
    if (mkdir("/cu-links", 0755) != 0 || !coreutil_write_fixture("/cu-links/source", "linked\n")) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: could not create link fixtures");
        ok = false;
    }
    struct stat link_a;
    struct stat link_b;
    ok &= coreutil_check("ln hard", CU_ARGS("/bin/ln", "/cu-links/source", "/cu-links/hard"), 0, "", "", NULL) &&
          stat("/cu-links/source", &link_a) == 0 && stat("/cu-links/hard", &link_b) == 0 &&
          link_a.st_dev == link_b.st_dev && link_a.st_ino == link_b.st_ino && link_a.st_nlink == 2 &&
          link_b.st_nlink == 2 && zlib_file_matches("/cu-links/hard", "linked\n", 7);
    ok &= coreutil_check("test -ef hard link", CU_ARGS("/bin/test", "/cu-links/source", "-ef", "/cu-links/hard"), 0, "",
                         "", NULL);
    ok &= coreutil_check("ln shared data",
                         CU_ARGS("/bin/dd", "if=/cu-fixture.txt", "of=/cu-links/hard", "bs=4", "status=none"), 0, "",
                         "", NULL) &&
          zlib_file_matches("/cu-links/source", content, strlen(content));
    ok &= coreutil_check("ln -s", CU_ARGS("/bin/ln", "-s", "source", "/cu-links/sym"), 0, "", "", NULL);
    ok &= coreutil_check("test -L", CU_ARGS("/bin/test", "-L", "/cu-links/sym"), 0, "", "", NULL) &&
          coreutil_check("test -h regular", CU_ARGS("/bin/test", "-h", "/cu-links/source"), 1, "", "", NULL) &&
          coreutil_check("test symlink target", CU_ARGS("/bin/test", "-e", "/cu-links/sym"), 0, "", "", NULL);
    ok &= lstat("/cu-links/sym", &link_a) == 0 && S_ISLNK(link_a.st_mode) && stat("/cu-links/sym", &link_b) == 0 &&
          S_ISREG(link_b.st_mode);
    {
        char target[64];
        const ssize_t length = readlink("/cu-links/sym", target, sizeof(target));
        if (length != 6 || memcmp(target, "source", 6) != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario coreutils: readlink returned %d instead of source", (int)length);
            ok = false;
        }
        char output[4096];
        size_t output_len = 0;
        char *args[] = {"/bin/ls", "-l", "/cu-links/sym", NULL};
        ok &= run_captured("ls symlink", args[0], args, output, sizeof(output), &output_len) && output[0] == 'l' &&
              strstr(output, " -> source\n") != NULL;
    }
    ok &= coreutil_check("ln -sf", CU_ARGS("/bin/ln", "-sf", "source", "/cu-links/sym"), 0, "", "", NULL);
    ok &= coreutil_check("ln dangling", CU_ARGS("/bin/ln", "-s", "/no/such/target", "/cu-links/dangling"), 0, "", "",
                         NULL) &&
          coreutil_check("test dangling target", CU_ARGS("/bin/test", "-e", "/cu-links/dangling"), 1, "", "", NULL) &&
          coreutil_check("test dangling link", CU_ARGS("/bin/test", "-L", "/cu-links/dangling"), 0, "", "", NULL);
    ok &= coreutil_check("ln self loop", CU_ARGS("/bin/ln", "-s", "loop", "/cu-links/loop"), 0, "", "", NULL) &&
          coreutil_check("test self loop", CU_ARGS("/bin/test", "-e", "/cu-links/loop"), 1, "", "", NULL) &&
          coreutil_check("test self loop lstat", CU_ARGS("/bin/test", "-L", "/cu-links/loop"), 0, "", "", NULL);
    ok &= coreutil_check("ln directory symlink", CU_ARGS("/bin/ln", "-s", "/cu-links", "/cu-links/dir"), 0, "", "",
                         NULL) &&
          coreutil_check("pwd -L symlink", CU_ARGS("/bin/dash.elf", "-c", "cd /cu-links/dir; /bin/pwd -L"), 0,
                         "/cu-links/dir\n", "", NULL) &&
          coreutil_check("pwd -P symlink", CU_ARGS("/bin/dash.elf", "-c", "cd /cu-links/dir; /bin/pwd -P"), 0,
                         "/cu-links\n", "", NULL);
    {
        char output[4096];
        size_t output_len = 0;
        char *args[] = {"/bin/ls", "-l", "/cu-links/dir", NULL};
        ok &= run_captured("ls -l symlink directory", args[0], args, output, sizeof(output), &output_len) &&
              output[0] == 'l' && strstr(output, " -> /cu-links\n") != NULL;
        args[1] = (char *)"/cu-links/dir";
        args[2] = NULL;
        output_len = 0;
        ok &= run_captured("ls follows directory operand", args[0], args, output, sizeof(output), &output_len) &&
              strstr(output, "source\n") != NULL && strstr(output, " -> ") == NULL;
    }
    {
        char target[256];
        memset(target, 'x', 63);
        target[63] = '\0';
        ok &= coreutil_check("ln long target", CU_ARGS("/bin/ln", "-s", target, "/cu-links/long"), 0, "", "", NULL);
        char output[4096];
        size_t output_len = 0;
        char *args[] = {"/bin/ls", "-l", "/cu-links/long", NULL};
        char expected[320];
        snprintf(expected, sizeof(expected), " -> %s\n", target);
        ok &= run_captured("ls bounded link target", args[0], args, output, sizeof(output), &output_len) &&
              strstr(output, expected) != NULL;
    }
    ok &= coreutil_check("ln directory refused", CU_ARGS("/bin/ln", "/cu-links", "/cu-links/dir-link"), 1, "",
                         "ln: /cu-links/dir-link: Operation not permitted\n", NULL);
    ok &= coreutil_write_fixture("/cu-links/force-source", "force-source\n") &&
          coreutil_write_fixture("/cu-links/force-destination", "force-destination\n");
    ok &= coreutil_check("ln -f missing source",
                         CU_ARGS("/bin/ln", "-f", "/cu-links/missing-source", "/cu-links/force-destination"), 1, "",
                         "ln: /cu-links/force-destination: No such file or directory\n", NULL) &&
          zlib_file_matches("/cu-links/force-destination", "force-destination\n", 18);
    ok &=
        coreutil_check("ln -f same path", CU_ARGS("/bin/ln", "-f", "/cu-links/force-source", "/cu-links/force-source"),
                       1, "", "ln: /cu-links/force-source and /cu-links/force-source are the same file\n", NULL) &&
        zlib_file_matches("/cu-links/force-source", "force-source\n", 13);
    ok &= coreutil_check("rm original link name", CU_ARGS("/bin/rm", "/cu-links/source"), 0, "", "", NULL) &&
          stat("/cu-links/hard", &link_a) == 0 && link_a.st_nlink == 1 &&
          zlib_file_matches("/cu-links/hard", content, strlen(content));
    ok &= coreutil_write_fixture("/cu-links/source", "new\n") &&
          zlib_file_matches("/cu-links/hard", content, strlen(content)) &&
          coreutil_check("rm recreated link name", CU_ARGS("/bin/rm", "/cu-links/source"), 0, "", "", NULL) &&
          zlib_file_matches("/cu-links/hard", content, strlen(content));
    ok &= coreutil_check("rm symlink only", CU_ARGS("/bin/rm", "/cu-links/sym"), 0, "", "", NULL) &&
          zlib_file_matches("/cu-links/hard", content, strlen(content));

    if (have_fat_data) {
        if (mkdir("/data/cu-links", 0755) != 0 || !coreutil_write_fixture("/data/cu-links/source", "fat-link\n")) {
            LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: could not create FAT link fixtures");
            ok = false;
        }
        ok &= coreutil_check("ln FAT hard", CU_ARGS("/bin/ln", "/data/cu-links/source", "/data/cu-links/hard"), 0, "",
                             "", NULL) &&
              stat("/data/cu-links/source", &link_a) == 0 && stat("/data/cu-links/hard", &link_b) == 0 &&
              link_a.st_dev == link_b.st_dev && link_a.st_ino == link_b.st_ino && link_a.st_nlink == 2 &&
              link_b.st_nlink == 2;
        ok &= coreutil_check("ln FAT shared data",
                             CU_ARGS("/bin/dd", "if=/cu-fixture.txt", "of=/data/cu-links/hard", "bs=4", "status=none"),
                             0, "", "", NULL) &&
              zlib_file_matches("/data/cu-links/source", content, strlen(content));
        ok &= coreutil_check("rm FAT original", CU_ARGS("/bin/rm", "/data/cu-links/source"), 0, "", "", NULL) &&
              stat("/data/cu-links/hard", &link_a) == 0 && link_a.st_nlink == 1;
        ok &= coreutil_check("ln FAT symlink", CU_ARGS("/bin/ln", "-s", "/cu-fixture.txt", "/data/cu-links/sym"), 0, "",
                             "", NULL) &&
              lstat("/data/cu-links/sym", &link_a) == 0 && S_ISLNK(link_a.st_mode) &&
              coreutil_check("cat FAT symlink", CU_ARGS("/bin/cat", "/data/cu-links/sym"), 0, content, "", NULL) &&
              coreutil_check("rm FAT symlink", CU_ARGS("/bin/rm", "/data/cu-links/sym"), 0, "", "", NULL) &&
              zlib_file_matches("/cu-fixture.txt", content, strlen(content));
        ok &= coreutil_check("touch FAT empty", CU_ARGS("/bin/touch", "/data/cu-links/empty"), 0, "", "", NULL) &&
              coreutil_check("ln FAT empty", CU_ARGS("/bin/ln", "/data/cu-links/empty", "/data/cu-links/empty2"), 0, "",
                             "", NULL) &&
              stat("/data/cu-links/empty", &link_a) == 0 && stat("/data/cu-links/empty2", &link_b) == 0 &&
              link_a.st_ino == link_b.st_ino && link_a.st_ino != 0 && link_a.st_nlink == 2 &&
              coreutil_check("rm FAT empty first", CU_ARGS("/bin/rm", "/data/cu-links/empty"), 0, "", "", NULL) &&
              coreutil_check("rm FAT empty last", CU_ARGS("/bin/rm", "/data/cu-links/empty2"), 0, "", "", NULL);
    }
    coreutil_cleanup_tree("/cu-links", 0);
    coreutil_cleanup_tree("/data/cu-links", 0);

    static char sort_text[] = "/cu-sort-text.txt";
    static char sort_numeric[] = "/cu-sort-numeric.txt";
    static char sort_unterminated[] = "/cu-sort-unterminated.txt";
    ok &= coreutil_write_fixture(sort_text, "pear\napple\nOrange\nbanana\napple\n") &&
          coreutil_write_fixture(sort_numeric, "10\n-2\n1.0\n1\n20\n1.5\n") &&
          coreutil_write_fixture(sort_unterminated, "zeta\nalpha\nmiddle");
    ok &= coreutil_check("sort unterminated records", CU_ARGS("/bin/sort", sort_unterminated), 0,
                         "alpha\nmiddle\nzeta\n", "", NULL);
    ok &= coreutil_check("sort text", CU_ARGS("/bin/sort", sort_text), 0, "Orange\napple\napple\nbanana\npear\n", "",
                         NULL);
    ok &= coreutil_check("sort -f", CU_ARGS("/bin/sort", "-f", sort_text), 0, "apple\napple\nbanana\nOrange\npear\n",
                         "", NULL);
    ok &= coreutil_check("sort -r", CU_ARGS("/bin/sort", "-r", sort_text), 0, "pear\nbanana\napple\napple\nOrange\n",
                         "", NULL);
    ok &=
        coreutil_check("sort -u", CU_ARGS("/bin/sort", "-u", sort_text), 0, "Orange\napple\nbanana\npear\n", "", NULL);
    ok &= coreutil_check("sort -n", CU_ARGS("/bin/sort", "-n", sort_numeric), 0, "-2\n1.0\n1\n1.5\n10\n20\n", "", NULL);
    ok &=
        coreutil_check("sort -nr", CU_ARGS("/bin/sort", "-nr", sort_numeric), 0, "20\n10\n1.5\n1.0\n1\n-2\n", "", NULL);
    ok &= coreutil_check("sort -nu", CU_ARGS("/bin/sort", "-nu", sort_numeric), 0, "-2\n1.0\n1.5\n10\n20\n", "", NULL);
    ok &= coreutil_check("sort -o", CU_ARGS("/bin/sort", "-o", "/cu-sort-output.txt", sort_text), 0, "", "", NULL) &&
          zlib_file_matches("/cu-sort-output.txt", "Orange\napple\napple\nbanana\npear\n", 31);
    ok &= coreutil_check("sort missing", CU_ARGS("/bin/sort", "/cu-no-such-file"), 1, "",
                         "sort: /cu-no-such-file: No such file or directory\n", NULL);

    // A line can cross the streaming buffer without being split or truncated.
    static char sort_long[70001];
    static char sort_long_input[70007];
    static char sort_long_expected[70007];
    memset(sort_long, 'x', 70000);
    sort_long[70000] = '\n';
    memcpy(sort_long_input, sort_long, sizeof(sort_long));
    memcpy(sort_long_input + sizeof(sort_long), "first\n", 6);
    memcpy(sort_long_expected, "first\n", 6);
    memcpy(sort_long_expected + 6, sort_long, sizeof(sort_long));
    ok &= zlib_write_file("/cu-sort-long-input", sort_long_input, sizeof(sort_long_input)) &&
          coreutil_check("sort long line", CU_ARGS("/bin/sort", "-o", "/cu-sort-long-output", "/cu-sort-long-input"), 0,
                         "", "", NULL) &&
          zlib_file_matches("/cu-sort-long-output", sort_long_expected, sizeof(sort_long_expected));
    unlink(sort_text);
    unlink(sort_numeric);
    unlink(sort_unterminated);
    unlink("/cu-sort-output.txt");
    unlink("/cu-sort-long-input");
    unlink("/cu-sort-long-output");

    // Text matching and editing, adjacent-line filters, tree expressions and
    // argv construction all run as separate native programs.
    static char grep_text[] = "/cu-grep.txt";
    static char grep_dots[] = "/cu-grep-dots.txt";
    static char grep_patterns[] = "/cu-grep-patterns.txt";
    static char uniq_text[] = "/cu-uniq.txt";
    static char uniq_fields[] = "/cu-uniq-fields.txt";
    static char uniq_chars[] = "/cu-uniq-chars.txt";
    ok &= coreutil_write_fixture(grep_text, "alpha\nBeta 123\nalphabet\nAAA\nfoo bar\nlast") &&
          coreutil_write_fixture(grep_dots, "a.c\nabc\n") &&
          coreutil_write_fixture(grep_patterns, "^Beta [0-9]+$\n^last$\n") &&
          coreutil_write_fixture(uniq_text, "one\none\ntwo\ntwo\ntwo\nthree\none\n") &&
          coreutil_write_fixture(uniq_fields, "x same\ny same\nz other\n") &&
          coreutil_write_fixture(uniq_chars, "aaX\nabX\nbbY\n");

    ok &= coreutil_check("grep basic", CU_ARGS("/bin/grep", "alpha", grep_text), 0, "alpha\nalphabet\n", "", NULL);
    ok &= coreutil_check("grep no match", CU_ARGS("/bin/grep", "absent", grep_text), 1, "", "", NULL);
    ok &= coreutil_check("grep ERE anchors", CU_ARGS("/bin/grep", "-nE", "^(alpha|AAA)$", grep_text), 0,
                         "1:alpha\n4:AAA\n", "", NULL);
    ok &= coreutil_check("grep inverted final line", CU_ARGS("/bin/grep", "-v", "^a", grep_text), 0,
                         "Beta 123\nAAA\nfoo bar\nlast", "", NULL);
    ok &= coreutil_check("grep word", CU_ARGS("/bin/grep", "-w", "alpha", grep_text), 0, "alpha\n", "", NULL);
    ok &= coreutil_check("grep whole line", CU_ARGS("/bin/grep", "-x", "alpha", grep_text), 0, "alpha\n", "", NULL);
    ok &= coreutil_check("grep regex dot", CU_ARGS("/bin/grep", "a.c", grep_dots), 0, "a.c\nabc\n", "", NULL);
    ok &= coreutil_check("grep fixed dot", CU_ARGS("/bin/grep", "-F", "a.c", grep_dots), 0, "a.c\n", "", NULL);
    ok &= coreutil_check("grep patterns and fold", CU_ARGS("/bin/grep", "-i", "-e", "beta", "-e", "aaa", grep_text), 0,
                         "Beta 123\nAAA\n", "", NULL);
    ok &= coreutil_check("grep pattern file", CU_ARGS("/bin/grep", "-E", "-f", grep_patterns, grep_text), 0,
                         "Beta 123\nlast", "", NULL);
    ok &= coreutil_check("grep counts and names", CU_ARGS("/bin/grep", "-c", "alpha", grep_text, grep_text), 0,
                         "/cu-grep.txt:2\n/cu-grep.txt:2\n", "", NULL);
    ok &= coreutil_check("grep files with matches", CU_ARGS("/bin/grep", "-l", "alpha", grep_text, grep_dots), 0,
                         "/cu-grep.txt\n", "", NULL);
    ok &= coreutil_check("grep files without matches", CU_ARGS("/bin/grep", "-L", "alpha", grep_text, grep_dots), 0,
                         "/cu-grep-dots.txt\n", "", NULL);
    ok &= coreutil_check("grep missing", CU_ARGS("/bin/grep", "x", "/cu-no-such-file"), 2, "",
                         "grep: /cu-no-such-file: No such file or directory\n", NULL);
    ok &= coreutil_check("grep silent missing", CU_ARGS("/bin/grep", "-s", "x", "/cu-no-such-file"), 2, "", "", NULL);
    ok &= coreutil_check("grep invalid regex", CU_ARGS("/bin/grep", "[", grep_text), 2, "",
                         "grep: unterminated bracket expression\n", NULL);
    ok &= coreutil_check("grep usage", CU_ARGS("/bin/grep"), 2, "",
                         "usage: grep [-EFHhLchilnqsvwx] [-e pattern] [-f file] [pattern] [file ...]\n", NULL);
    ok &= coreutil_check("grep help", CU_ARGS("/bin/grep", "--help"), 0,
                         "usage: grep [-EFHhLchilnqsvwx] [-e pattern] [-f file] [pattern] [file ...]\n\n"
                         "print lines matching a pattern\n",
                         "", NULL);
    ok &= coreutil_pipeline(CU_ARGS("/bin/seq", "10"), CU_ARGS("/bin/grep", "-E", "^[2468]$|10"), "2\n4\n6\n8\n10\n");

    ok &= coreutil_check("uniq", CU_ARGS("/bin/uniq", uniq_text), 0, "one\ntwo\nthree\none\n", "", NULL);
    ok &= coreutil_check("uniq counts", CU_ARGS("/bin/uniq", "-c", uniq_text), 0,
                         "      2 one\n      3 two\n      1 three\n      1 one\n", "", NULL);
    ok &= coreutil_check("uniq repeated", CU_ARGS("/bin/uniq", "-d", uniq_text), 0, "one\ntwo\n", "", NULL);
    ok &= coreutil_check("uniq unique", CU_ARGS("/bin/uniq", "-u", uniq_text), 0, "three\none\n", "", NULL);
    ok &= coreutil_check("uniq repeated and unique", CU_ARGS("/bin/uniq", "-du", uniq_text), 0, "", "", NULL);
    ok &=
        coreutil_check("uniq skip fields", CU_ARGS("/bin/uniq", "-f1", uniq_fields), 0, "x same\nz other\n", "", NULL);
    ok &= coreutil_check("uniq skip bytes", CU_ARGS("/bin/uniq", "-s2", uniq_chars), 0, "aaX\nbbY\n", "", NULL);
    ok &= coreutil_check("uniq output file", CU_ARGS("/bin/uniq", uniq_text, "/cu-uniq-output"), 0, "", "", NULL) &&
          zlib_file_matches("/cu-uniq-output", "one\ntwo\nthree\none\n", sizeof("one\ntwo\nthree\none\n") - 1);
    ok &= coreutil_check("uniq missing", CU_ARGS("/bin/uniq", "/cu-no-such-file"), 1, "",
                         "uniq: /cu-no-such-file: No such file or directory\n", NULL);
    ok &= coreutil_check("uniq bad skip", CU_ARGS("/bin/uniq", "-f", "x"), 2, "", "uniq: field count: 'x'\n", NULL);
    ok &= coreutil_pipeline(CU_ARGS("/bin/cat", uniq_text), CU_ARGS("/bin/uniq", "-d"), "one\ntwo\n");

    ok &= coreutil_check("sed global substitute", CU_ARGS("/bin/sed", "s/a/A/g", fixture), 0,
                         "AlphA\nbetA\ngAmmA\ndeltA\n", "", NULL);
    ok &= coreutil_check("sed numbered substitute", CU_ARGS("/bin/sed", "s/a/@/2", fixture), 0,
                         "alph@\nbeta\ngamm@\ndelta\n", "", NULL);
    ok &= coreutil_check("sed zero-length global", CU_ARGS("/bin/sed", "s/x*/-/g", plain), 0, "-a-b-c-\n", "", NULL);
    ok &= coreutil_check("sed address range", CU_ARGS("/bin/sed", "-n", "2,3p", fixture), 0, "beta\ngamma\n", "", NULL);
    ok &= coreutil_check("sed last address", CU_ARGS("/bin/sed", "-n", "$p", fixture), 0, "delta\n", "", NULL);
    ok &= coreutil_check("sed negated address", CU_ARGS("/bin/sed", "2!d", fixture), 0, "beta\n", "", NULL);
    ok &= coreutil_check("sed ERE captures", CU_ARGS("/bin/sed", "-En", "s/^(.*)a$/[\\1]/p", fixture), 0,
                         "[alph]\n[bet]\n[gamm]\n[delt]\n", "", NULL);
    ok &= coreutil_check("sed command group", CU_ARGS("/bin/sed", "-n", "2,3{s/a/X/;p;}", fixture), 0, "betX\ngXmma\n",
                         "", NULL);
    ok &= coreutil_check("sed transliterate", CU_ARGS("/bin/sed", "y/ab/AB/", fixture), 0,
                         "AlphA\nBetA\ngAmmA\ndeltA\n", "", NULL);
    ok &= coreutil_check("sed append and insert", CU_ARGS("/bin/sed", "2a after\n3i before", fixture), 0,
                         "alpha\nbeta\nafter\nbefore\ngamma\ndelta\n", "", NULL);
    ok &= coreutil_check("sed change range", CU_ARGS("/bin/sed", "2,3cchange", fixture), 0, "alpha\nchange\ndelta\n",
                         "", NULL);
    ok &= coreutil_check("sed hold and next", CU_ARGS("/bin/sed", "-n", "h;n;g;p", fixture), 0, "alpha\ngamma\n", "",
                         NULL);
    ok &= coreutil_check("sed next print", CU_ARGS("/bin/sed", "-n", "n;p", fixture), 0, "beta\ndelta\n", "", NULL);
    ok &= coreutil_check("sed multiple scripts", CU_ARGS("/bin/sed", "-n", "-e", "2p", "-e", "3p", fixture), 0,
                         "beta\ngamma\n", "", NULL);
    ok &= coreutil_check("sed previous regex", CU_ARGS("/bin/sed", "-e", "s/a/A/", "-e", "s//X/", fixture), 0,
                         "AlphX\nbetA\ngAmmX\ndeltA\n", "", NULL);
    ok &= coreutil_write_fixture("/cu-sed-script", "2d\n$s/a/A/\n") &&
          coreutil_check("sed script file", CU_ARGS("/bin/sed", "-f", "/cu-sed-script", fixture), 0,
                         "alpha\ngamma\ndeltA\n", "", NULL);
    ok &= coreutil_check("sed write file", CU_ARGS("/bin/sed", "-n", "s/a/A/w /cu-sed-write", fixture), 0, "", "",
                         NULL) &&
          zlib_file_matches("/cu-sed-write", "Alpha\nbetA\ngAmma\ndeltA\n", sizeof("Alpha\nbetA\ngAmma\ndeltA\n") - 1);
    ok &= coreutil_check("sed read file", CU_ARGS("/bin/sed", "2r /cu-plain.txt", fixture), 0,
                         "alpha\nbeta\nabc\ngamma\ndelta\n", "", NULL);
    ok &= coreutil_check("sed empty script", CU_ARGS("/bin/sed", "", fixture), 0, content, "", NULL);
    ok &= coreutil_check("sed missing", CU_ARGS("/bin/sed", "p", "/cu-no-such-file"), 1, "",
                         "sed: /cu-no-such-file: No such file or directory\n", NULL);
    ok &= coreutil_check("sed bad occurrence", CU_ARGS("/bin/sed", "s/a/b/0", fixture), 2, "",
                         "sed: substitution occurrence starts at 1\n", NULL);
    ok &= coreutil_check("sed unsupported interval", CU_ARGS("/bin/sed", "s/a\\{2\\}/x/", fixture), 2, "",
                         "sed: interval expressions are not supported\n", NULL);
    ok &= coreutil_pipeline(CU_ARGS("/bin/cat", fixture), CU_ARGS("/bin/sed", "-n", "2,4p"), "beta\ngamma\ndelta\n");

    coreutil_cleanup_tree("/cu-find-tree", 0);
    if (mkdir("/cu-find-tree", 0755) != 0 || mkdir("/cu-find-tree/a", 0755) != 0 ||
        mkdir("/cu-find-tree/a/sub", 0755) != 0 || mkdir("/cu-find-tree/empty", 0755) != 0 ||
        !coreutil_write_fixture("/cu-find-tree/a/one.txt", "one\n") ||
        !coreutil_write_fixture("/cu-find-tree/a/sub/two.txt", "two\n") ||
        !coreutil_write_fixture("/cu-find-tree/root.c", "root\n") ||
        !coreutil_write_fixture("/cu-find-tree/empty-file", "") || symlink("a/one.txt", "/cu-find-tree/link") != 0) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: could not create find fixtures");
        ok = false;
    }
    ok &= coreutil_check("find names", CU_ARGS("/bin/find", "/cu-find-tree", "-name", "*.txt"), 0,
                         "/cu-find-tree/a/one.txt\n/cu-find-tree/a/sub/two.txt\n", "", NULL);
    ok &= coreutil_check("find types", CU_ARGS("/bin/find", "/cu-find-tree", "-type", "f"), 0,
                         "/cu-find-tree/a/one.txt\n/cu-find-tree/a/sub/two.txt\n/cu-find-tree/empty-file\n"
                         "/cu-find-tree/root.c\n",
                         "", NULL);
    ok &= coreutil_check("find depth", CU_ARGS("/bin/find", "/cu-find-tree", "-maxdepth", "1", "-type", "f"), 0,
                         "/cu-find-tree/empty-file\n/cu-find-tree/root.c\n", "", NULL);
    ok &= coreutil_check("find empty directory", CU_ARGS("/bin/find", "/cu-find-tree", "-type", "d", "-empty"), 0,
                         "/cu-find-tree/empty\n", "", NULL);
    ok &= coreutil_check("find prune",
                         CU_ARGS("/bin/find", "/cu-find-tree", "-name", "a", "-prune", "-o", "-type", "f", "-print"), 0,
                         "/cu-find-tree/empty-file\n/cu-find-tree/root.c\n", "", NULL);
    ok &= coreutil_check("find path", CU_ARGS("/bin/find", "/cu-find-tree", "-path", "*/sub/*"), 0,
                         "/cu-find-tree/a/sub/two.txt\n", "", NULL);
    ok &= coreutil_check("find link", CU_ARGS("/bin/find", "/cu-find-tree", "-type", "l"), 0, "/cu-find-tree/link\n",
                         "", NULL);
    ok &= coreutil_check("find follow root", CU_ARGS("/bin/find", "-L", "/cu-find-tree/link", "-type", "f"), 0,
                         "/cu-find-tree/link\n", "", NULL);
    ok &= coreutil_check("find default print", CU_ARGS("/bin/find", "/cu-find-tree", "-maxdepth", "0"), 0,
                         "/cu-find-tree\n", "", NULL);
    ok &= coreutil_check(
        "find exec", CU_ARGS("/bin/find", "/cu-find-tree", "-maxdepth", "0", "-exec", "/bin/echo", "GOT", "{}", ";"), 0,
        "GOT /cu-find-tree\n", "", NULL);
    ok &= coreutil_check("find missing", CU_ARGS("/bin/find", "/cu-no-such-file"), 1, "",
                         "find: /cu-no-such-file: No such file or directory\n", NULL);
    ok &= coreutil_check("find bad predicate", CU_ARGS("/bin/find", "/cu-find-tree", "-bogus"), 2, "",
                         "find: unknown predicate: -bogus\n", NULL);
    ok &= coreutil_check("find bad type", CU_ARGS("/bin/find", "/cu-find-tree", "-type", "z"), 2, "",
                         "find: invalid file type: z\n", NULL);
    {
        static const char find_zero[] = "/cu-find-tree\0";
        ok &= coreutil_check(
                  "find print0",
                  CU_ARGS("/bin/dash.elf", "-c", "/bin/find /cu-find-tree -maxdepth 0 -print0 > /cu-find-zero"), 0, "",
                  "", NULL) &&
              zlib_file_matches("/cu-find-zero", find_zero, sizeof(find_zero) - 1);
    }

    static char xargs_text[] = "/cu-xargs.txt";
    static char xargs_replace[] = "/cu-xargs-replace.txt";
    static char xargs_lines[] = "/cu-xargs-lines.txt";
    ok &= coreutil_write_fixture(xargs_text, "one \"two words\" three\nfour\n") &&
          coreutil_write_fixture(xargs_replace, "  one  \n\"two words\"\n") &&
          coreutil_write_fixture(xargs_lines, "a 1\nb 2\nc 3\n") && coreutil_write_fixture("/cu-empty", "");
    ok &= coreutil_check("xargs quoting and batches", CU_ARGS("/bin/xargs", "-n2", "echo"), 0,
                         "one two words\nthree four\n", "", xargs_text);
    ok &= coreutil_check("xargs trace", CU_ARGS("/bin/xargs", "-n2", "-t", "echo"), 0, "one two words\nthree four\n",
                         "echo one 'two words'\necho three four\n", xargs_text);
    ok &= coreutil_check("xargs replace", CU_ARGS("/bin/xargs", "-I{}", "echo", "<{}>"), 0, "<one  >\n<two words>\n",
                         "", xargs_replace);
    ok &= coreutil_check("xargs logical lines", CU_ARGS("/bin/xargs", "-L2", "echo"), 0, "a 1 b 2\nc 3\n", "",
                         xargs_lines);
    {
        static const uint8_t zero_items[] = {'a', 0, 't', 'w', 'o', ' ', 'w', 'o', 'r', 'd', 's', 0, 0};
        ok &= zlib_write_file("/cu-xargs-zero", zero_items, sizeof(zero_items)) &&
              coreutil_check("xargs NUL items", CU_ARGS("/bin/xargs", "-0", "-n1", "echo"), 0, "a\ntwo words\n\n", "",
                             "/cu-xargs-zero");
    }
    ok &= coreutil_write_fixture("/cu-xargs-colon", "a:b c::") &&
          coreutil_check("xargs delimiter", CU_ARGS("/bin/xargs", "-d", ":", "-n1", "echo"), 0, "a\nb c\n\n", "",
                         "/cu-xargs-colon");
    ok &= coreutil_write_fixture("/cu-xargs-eof", "one two STOP three\n") &&
          coreutil_check("xargs logical EOF", CU_ARGS("/bin/xargs", "-E", "STOP", "echo"), 0, "one two\n", "",
                         "/cu-xargs-eof");
    ok &= coreutil_check("xargs empty default", CU_ARGS("/bin/xargs", "echo"), 0, "\n", "", "/cu-empty");
    ok &= coreutil_check("xargs empty -r", CU_ARGS("/bin/xargs", "-r", "echo"), 0, "", "", "/cu-empty");
    ok &= coreutil_check("xargs not found", CU_ARGS("/bin/xargs", "/no/such/cu"), 127, "",
                         "xargs: /no/such/cu: No such file or directory\n", "/cu-empty");
    ok &= coreutil_check("xargs false", CU_ARGS("/bin/xargs", "/bin/false"), 123, "", "", "/cu-empty");
    ok &= coreutil_check("xargs abort 255", CU_ARGS("/bin/xargs", "/bin/dash.elf", "-c", "exit 255"), 124, "",
                         "xargs: /bin/dash.elf: exited with status 255; aborting\n", "/cu-empty");
    ok &= coreutil_write_fixture("/cu-xargs-bad", "\"unterminated") &&
          coreutil_check("xargs unmatched quote", CU_ARGS("/bin/xargs", "echo"), 1, "", "xargs: unmatched quote\n",
                         "/cu-xargs-bad");
    ok &= coreutil_check("xargs bad batch", CU_ARGS("/bin/xargs", "-n0"), 2, "", "xargs: argument count: '0'\n", NULL);
    ok &= coreutil_pipeline(CU_ARGS("/bin/seq", "5"), CU_ARGS("/bin/xargs", "-n2", "echo"), "1 2\n3 4\n5\n");
    ok &= coreutil_check("dash text pipeline",
                         CU_ARGS("/bin/dash.elf", "-c", "seq 8 | grep -E '^[2468]$' | sed 's/^/n=/' | xargs -n2 echo"),
                         0, "n=2 n=4\nn=6 n=8\n", "", NULL);
    ok &= coreutil_check("dash find pipeline",
                         CU_ARGS("/bin/dash.elf", "-c", "find /cu-find-tree -name '*.txt' | sed 's!.*/!!' | sort"), 0,
                         "one.txt\ntwo.txt\n", "", NULL);
    coreutil_cleanup_tree("/cu-find-tree", 0);
    unlink("/cu-find-zero");

    // A line can cross the 64 KiB reader buffer in each line-oriented filter.
    ok &= zlib_write_file("/cu-long-line", sort_long, sizeof(sort_long)) &&
          coreutil_check("grep long line", CU_ARGS("/bin/dash.elf", "-c", "grep -F xxx /cu-long-line > /cu-grep-long"),
                         0, "", "", NULL) &&
          zlib_file_matches("/cu-grep-long", sort_long, sizeof(sort_long)) &&
          coreutil_check("sed long line", CU_ARGS("/bin/dash.elf", "-c", "sed '' /cu-long-line > /cu-sed-long"), 0, "",
                         "", NULL) &&
          zlib_file_matches("/cu-sed-long", sort_long, sizeof(sort_long)) &&
          coreutil_check("uniq long line", CU_ARGS("/bin/dash.elf", "-c", "uniq /cu-long-line /cu-uniq-long"), 0, "",
                         "", NULL) &&
          zlib_file_matches("/cu-uniq-long", sort_long, sizeof(sort_long));

    unlink(grep_text);
    unlink(grep_dots);
    unlink(grep_patterns);
    unlink(uniq_text);
    unlink(uniq_fields);
    unlink(uniq_chars);
    unlink("/cu-uniq-output");
    unlink("/cu-sed-script");
    unlink("/cu-sed-write");
    unlink(xargs_text);
    unlink(xargs_replace);
    unlink(xargs_lines);
    unlink("/cu-xargs-zero");
    unlink("/cu-xargs-colon");
    unlink("/cu-xargs-eof");
    unlink("/cu-xargs-bad");
    unlink("/cu-empty");
    unlink("/cu-long-line");
    unlink("/cu-grep-long");
    unlink("/cu-sed-long");
    unlink("/cu-uniq-long");

    // File creation, trees, block copies, disk usage and rename fallback.
    coreutil_cleanup_tree("/cu-fileops", 0);
    coreutil_cleanup_tree("/data/cu-fileops", 0);
    if (mkdir("/cu-fileops", 0755) != 0 || !coreutil_write_fixture("/cu-fileops/source.txt", content)) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: could not create the file-operation fixtures");
        ok = false;
    }

    ok &= coreutil_check("mkdir -p", CU_ARGS("/bin/mkdir", "-p", "/cu-fileops/tree/sub/deep"), 0, "", "", NULL);
    struct stat made;
    if (stat("/cu-fileops/tree/sub/deep", &made) != 0 || !S_ISDIR(made.st_mode)) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: mkdir -p did not make the nested directory");
        ok = false;
    }
    ok &=
        coreutil_check("mkdir -p existing", CU_ARGS("/bin/mkdir", "-p", "/cu-fileops/tree/sub/deep"), 0, "", "", NULL);
    if (root_is_unifs) {
        ok &= coreutil_check("mkdir -m", CU_ARGS("/bin/mkdir", "-m0700", "/cu-fileops/mode"), 0, "", "", NULL);
        if (stat("/cu-fileops/mode", &made) != 0 || (made.st_mode & 07777) != 0700) {
            LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: mkdir -m did not store the mode");
            ok = false;
        }
    }
    ok &= coreutil_check("mkdir existing file", CU_ARGS("/bin/mkdir", "/cu-fileops/source.txt"), 1, "",
                         "mkdir: /cu-fileops/source.txt: File exists\n", NULL);
    ok &= coreutil_check("mkdir empty path", CU_ARGS("/bin/mkdir", "-p", ""), 1, "",
                         "mkdir: : No such file or directory\n", NULL);

    char large[600];
    memset(large, 'x', sizeof(large));
    ok &= zlib_write_file("/cu-fileops/tree/sub/data.bin", large, sizeof(large));
    ok &= coreutil_check("cp file", CU_ARGS("/bin/cp", "/cu-fileops/source.txt", "/cu-fileops/copy.txt"), 0, "", "",
                         NULL);
    ok &= zlib_file_matches("/cu-fileops/copy.txt", content, strlen(content));
    ok &= coreutil_check("cp into directory", CU_ARGS("/bin/cp", "/cu-fileops/source.txt", "/cu-fileops/tree"), 0, "",
                         "", NULL);
    ok &= zlib_file_matches("/cu-fileops/tree/source.txt", content, strlen(content));
    ok &= coreutil_check("cp recursive", CU_ARGS("/bin/cp", "-R", "/cu-fileops/tree", "/cu-fileops/copied"), 0, "", "",
                         NULL);
    ok &= zlib_file_matches("/cu-fileops/copied/sub/data.bin", large, sizeof(large));
    ok &= coreutil_check("cp into itself", CU_ARGS("/bin/cp", "-R", "/cu-fileops/tree", "/cu-fileops/tree/sub"), 1, "",
                         "cp: cannot copy /cu-fileops/tree into itself\n", NULL);
    coreutil_cleanup_tree("/cu-fileops/copied", 0);
    ok &= coreutil_check("cp directory without -R", CU_ARGS("/bin/cp", "/cu-fileops/tree", "/cu-fileops/no-tree"), 1,
                         "", "cp: /cu-fileops/tree: Is a directory\n", NULL);
    ok &= coreutil_check("cp same file", CU_ARGS("/bin/cp", "/cu-fileops/source.txt", "/cu-fileops/source.txt"), 1, "",
                         "cp: /cu-fileops/source.txt and /cu-fileops/source.txt are the same file\n", NULL);
    ok &= zlib_file_matches("/cu-fileops/source.txt", content, strlen(content));

    ok &= coreutil_write_fixture("/cu-fileops/second.txt", "second\n") &&
          coreutil_check("mkdir multiple target", CU_ARGS("/bin/mkdir", "/cu-fileops/multiple"), 0, "", "", NULL);
    ok &= coreutil_check("cp multiple",
                         CU_ARGS("/bin/cp", "/cu-fileops/source.txt", "/cu-fileops/second.txt", "/cu-fileops/multiple"),
                         0, "", "", NULL);
    ok &= zlib_file_matches("/cu-fileops/multiple/source.txt", content, strlen(content)) &&
          zlib_file_matches("/cu-fileops/multiple/second.txt", "second\n", 7);

    const struct timespec copy_times[2] = {{946684800, 0}, {946771200, 0}};
    ok &= utimensat(AT_FDCWD, "/cu-fileops/source.txt", copy_times, 0) == 0;
    ok &= coreutil_check("cp -p", CU_ARGS("/bin/cp", "-p", "/cu-fileops/source.txt", "/cu-fileops/preserved.txt"), 0,
                         "", "", NULL);
    struct stat preserved;
    const mode_t preserved_mode = root_is_unifs ? 0644 : 0755;
    if (stat("/cu-fileops/preserved.txt", &preserved) != 0 || (preserved.st_mode & 07777) != preserved_mode ||
        preserved.st_mtime != 946771200) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: cp -p did not preserve mode and mtime");
        ok = false;
    }

    ok &= coreutil_check("du file", CU_ARGS("/bin/du", "/cu-fileops/tree/sub/data.bin"), 0,
                         "2\t/cu-fileops/tree/sub/data.bin\n", "", NULL);
    ok &= coreutil_check("du -k", CU_ARGS("/bin/du", "-k", "/cu-fileops/tree/sub/data.bin"), 0,
                         "1\t/cu-fileops/tree/sub/data.bin\n", "", NULL);
    ok &= coreutil_check("du summary", CU_ARGS("/bin/du", "-s", "/cu-fileops/tree"), 0, "3\t/cu-fileops/tree\n", "",
                         NULL);
    ok &= coreutil_check("du -sk", CU_ARGS("/bin/du", "-sk", "/cu-fileops/tree"), 0, "2\t/cu-fileops/tree\n", "", NULL);
    ok &= coreutil_check("du total", CU_ARGS("/bin/du", "-sc", "/cu-fileops/tree", "/cu-fileops/tree"), 0,
                         "3\t/cu-fileops/tree\n3\t/cu-fileops/tree\n6\ttotal\n", "", NULL);

    ok &= coreutil_check(
        "dd copy", CU_ARGS("/bin/dd", "if=/cu-fileops/source.txt", "of=/cu-fileops/dd.out", "bs=4", "status=none"), 0,
        "", "", NULL);
    ok &= zlib_file_matches("/cu-fileops/dd.out", content, strlen(content));
    ok &=
        coreutil_check("dd stdin count", CU_ARGS("/bin/dd", "bs=4", "count=1", "status=none"), 0, "alph", "", fixture);
    ok &= coreutil_check("dd skip count",
                         CU_ARGS("/bin/dd", "if=/cu-fileops/source.txt", "of=/cu-fileops/dd-skip", "bs=2x2", "skip=1",
                                 "count=2", "status=none"),
                         0, "", "", NULL);
    ok &= zlib_file_matches("/cu-fileops/dd-skip", "a\nbeta\ng", 8);
    ok &= coreutil_check("dd records",
                         CU_ARGS("/bin/dd", "if=/cu-fileops/source.txt", "of=/cu-fileops/dd-records", "bs=5"), 0, "",
                         "4+1 records in\n4+1 records out\n", NULL);
    ok &= coreutil_check(
        "dd seek",
        CU_ARGS("/bin/dd", "if=/cu-fileops/source.txt", "of=/cu-fileops/dd-seek", "bs=4", "seek=1", "status=none"), 0,
        "", "", NULL);
    uint8_t hole[27] = {0};
    memcpy(hole + 4, content, strlen(content));
    ok &= zlib_file_matches("/cu-fileops/dd-seek", hole, sizeof(hole));
    ok &= coreutil_write_fixture("/cu-fileops/dd-notrunc", "abcdefghij") &&
          coreutil_check("dd notrunc",
                         CU_ARGS("/bin/dd", "if=/cu-letters.txt", "of=/cu-fileops/dd-notrunc", "bs=1", "seek=2",
                                 "conv=notrunc", "status=none"),
                         0, "", "", NULL);
    ok &= zlib_file_matches("/cu-fileops/dd-notrunc", "aba1efghij", 10);
    ok &= coreutil_check("dd zero block size", CU_ARGS("/bin/dd", "bs=0"), 2, "", "dd: input block size: '0'\n", NULL);

    ok &= coreutil_write_fixture("/cu-fileops/move.txt", "move\n") &&
          coreutil_check("mv rename", CU_ARGS("/bin/mv", "/cu-fileops/move.txt", "/cu-fileops/renamed.txt"), 0, "", "",
                         NULL);
    ok &= access("/cu-fileops/move.txt", F_OK) != 0 && errno == ENOENT &&
          zlib_file_matches("/cu-fileops/renamed.txt", "move\n", 5);
    ok &= coreutil_check("mv into directory", CU_ARGS("/bin/mv", "/cu-fileops/renamed.txt", "/cu-fileops/tree"), 0, "",
                         "", NULL);
    ok &= zlib_file_matches("/cu-fileops/tree/renamed.txt", "move\n", 5);
    ok &= coreutil_check("mv directory containment", CU_ARGS("/bin/mv", "/cu-fileops/tree", "/cu-fileops/tree/sub"), 1,
                         "", "mv: cannot move /cu-fileops/tree into itself\n", NULL);
    ok &= coreutil_check("mkdir move tree", CU_ARGS("/bin/mkdir", "-p", "/cu-fileops/move-dir/sub"), 0, "", "", NULL) &&
          coreutil_write_fixture("/cu-fileops/move-dir/sub/data", "directory-move\n") &&
          coreutil_check("mv UNIFS directory", CU_ARGS("/bin/mv", "/cu-fileops/move-dir", "/cu-fileops/moved-dir"), 0,
                         "", "", NULL);
    ok &= access("/cu-fileops/move-dir", F_OK) != 0 && errno == ENOENT &&
          zlib_file_matches("/cu-fileops/moved-dir/sub/data", "directory-move\n", 15);

    if (have_fat_data) {
        ok &= coreutil_check("mkdir FAT fixtures", CU_ARGS("/bin/mkdir", "-p", "/data/cu-fileops"), 0, "", "", NULL);
        ok &= coreutil_check("mkdir FAT unsupported mode",
                             CU_ARGS("/bin/mkdir", "-m0700", "/data/cu-fileops/unsupported"), 1, "",
                             "mkdir: /data/cu-fileops/unsupported: Operation not permitted\n", NULL);
        if (stat("/data/cu-fileops/unsupported", &made) == 0 || errno != ENOENT) {
            LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: FAT mkdir created an entry after refusing its mode");
            ok = false;
        }
        ok &= coreutil_write_fixture("/data/cu-fileops/source", "fat-source\n") &&
              coreutil_write_fixture("/data/cu-fileops/destination", "old\n");
        ok &= coreutil_check("mv FAT overwrite",
                             CU_ARGS("/bin/mv", "/data/cu-fileops/source", "/data/cu-fileops/destination"), 0, "", "",
                             NULL);
        ok &= access("/data/cu-fileops/source", F_OK) != 0 && errno == ENOENT &&
              zlib_file_matches("/data/cu-fileops/destination", "fat-source\n", 11);
        ok &=
            zlib_write_file("/data/cu-fileops/empty-a", "", 0) && zlib_write_file("/data/cu-fileops/empty-b", "", 0) &&
            coreutil_check("cp distinct empty FAT files",
                           CU_ARGS("/bin/cp", "/data/cu-fileops/empty-a", "/data/cu-fileops/empty-b"), 0, "", "",
                           NULL) &&
            coreutil_check("mv distinct empty FAT files",
                           CU_ARGS("/bin/mv", "/data/cu-fileops/empty-a", "/data/cu-fileops/empty-b"), 0, "", "", NULL);
        ok &= access("/data/cu-fileops/empty-a", F_OK) != 0 && errno == ENOENT &&
              zlib_file_matches("/data/cu-fileops/empty-b", "", 0);

        if (root_is_unifs) {
            ok &= coreutil_write_fixture("/cu-fileops/plain-cross", "cross\n");
            ok &= coreutil_check("mv unrepresentable cross mode",
                                 CU_ARGS("/bin/mv", "/cu-fileops/plain-cross", "/data/cu-fileops/plain-cross"), 1, "",
                                 "mv: /data/cu-fileops/plain-cross: Operation not permitted\n", NULL);
            ok &= zlib_file_matches("/cu-fileops/plain-cross", "cross\n", 6) &&
                  access("/data/cu-fileops/plain-cross", F_OK) != 0 && errno == ENOENT;
            const uint8_t elf_program[] = {0x7f, 'E', 'L', 'F'};
            ok &= zlib_write_file("/cu-fileops/cross-program", elf_program, sizeof(elf_program)) &&
                  coreutil_check("mv cross filesystem",
                                 CU_ARGS("/bin/mv", "/cu-fileops/cross-program", "/data/cu-fileops/cross-program"), 0,
                                 "", "", NULL);
            ok &= access("/cu-fileops/cross-program", F_OK) != 0 && errno == ENOENT &&
                  zlib_file_matches("/data/cu-fileops/cross-program", elf_program, sizeof(elf_program));

            // This branch is a real UNIFS-to-FAT move. A live FAT root and
            // /data share a filesystem, so they cannot exercise the fallback.
            static char dangling_source[] = "/cu-fileops/dangling-cross";
            static char dangling_destination[] = "/data/cu-fileops/dangling-cross";
            static const char dangling_target[] = "/no/such/cu-dangling-target";
            const struct timespec dangling_times[2] = {{946771200, 0}, {946771200, 0}};
            const bool link_made = symlink(dangling_target, dangling_source) == 0 &&
                                   utimensat(AT_FDCWD, dangling_source, dangling_times, AT_SYMLINK_NOFOLLOW) == 0;
            const bool moved =
                coreutil_check("mv cross-FS dangling symlink",
                               CU_ARGS("/bin/mv", dangling_source, dangling_destination), 0, "", "", NULL);
            char moved_target[64];
            const ssize_t target_length = readlink(dangling_destination, moved_target, sizeof(moved_target));
            errno = 0;
            const bool source_gone = lstat(dangling_source, &made) != 0 && errno == ENOENT;
            errno = 0;
            const bool still_dangling = stat(dangling_destination, &made) != 0 && errno == ENOENT;
            ok &= link_made && moved && source_gone && still_dangling && lstat(dangling_destination, &made) == 0 &&
                  S_ISLNK(made.st_mode) && made.st_mtime == 946771200 &&
                  target_length == (ssize_t)(sizeof(dangling_target) - 1) &&
                  memcmp(moved_target, dangling_target, sizeof(dangling_target) - 1) == 0;
        }
    }

    if (root_is_unifs) {
        ok &= coreutil_check("rm boot entry refused", CU_ARGS("/bin/rm", "/etc/passwd"), 1, "",
                             "rm: /etc/passwd: Read-only file system\n", NULL);
        if (stat("/etc/passwd", &made) != 0 || !S_ISREG(made.st_mode)) {
            LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: an immutable boot entry disappeared");
            ok = false;
        }
    }
    ok &= coreutil_check("rm directory", CU_ARGS("/bin/rm", "/cu-fileops/moved-dir"), 1, "",
                         "rm: /cu-fileops/moved-dir: Is a directory\n", NULL);
    ok &= coreutil_check("rm -f missing", CU_ARGS("/bin/rm", "-f", "/cu-fileops/missing"), 0, "", "", NULL);
    ok &= coreutil_check("rm -f no operands", CU_ARGS("/bin/rm", "-f"), 0, "", "", NULL);
    ok &= coreutil_check("rm recursive", CU_ARGS("/bin/rm", "-r", "/cu-fileops/moved-dir"), 0, "", "", NULL);
    if (stat("/cu-fileops/moved-dir", &made) == 0 || errno != ENOENT) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: rm -r left the copied tree behind");
        ok = false;
    }
    ok &= coreutil_check("rm FAT tree", CU_ARGS("/bin/rm", "-rf", "/data/cu-fileops"), 0, "", "", NULL);
    ok &= coreutil_check("rm remaining tree", CU_ARGS("/bin/rm", "-r", "/cu-fileops"), 0, "", "", NULL);
    if (stat("/cu-fileops", &made) == 0 || errno != ENOENT) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario coreutils: rm -r left the fixture tree behind");
        ok = false;
    }
    coreutil_cleanup_tree("/cu-fileops", 0);
    coreutil_cleanup_tree("/data/cu-fileops", 0);

    unlink(fields);
    unlink(plain);
    unlink(cut_lines);
    unlink(small);
    unlink(letters);
    unlink(space);
    unlink(upper);
    unlink(digits);
    unlink(encoded);
    unlink(encoded_one);
    unlink(bad64);
    unlink(bad64_one_bits);
    unlink(bad64_two_bits);
    unlink(fixture);
    unlink(utf8);
    unlink(tee_path);
    return ok;
}

/* ---- net: sockets as descriptors. Only a boot with a network runs it; the
 * others report SKIP. The slirp host answers, refuses, or times out the test
 * HTTP port, and each outcome is checked all the way. */

static bool g_net_skipped;

static bool wait_for_network(void)
{
    NetStatus status;
    for (uint32_t waited = 0; waited < 10000; waited += 50) {
        if (net_status(&status) == 0 && status.configured && status.ip != 0)
            return true;
        sleep_ms(50);
    }
    return false;
}

static bool scenario_net(void)
{
    NetStatus status;
    if (net_status(&status) != 0 || status.nic == NET_NIC_NONE || !wait_for_network()) {
        g_net_skipped = true;
        return true;
    }

    struct sockaddr_in host;
    memset(&host, 0, sizeof(host));
    host.sin_family = AF_INET;
    host.sin_port = htons(NET_TEST_PORT);
    host.sin_addr.s_addr = inet_addr(NET_TEST_HOST);
    char response[512];

    /* A blocking connect either reaches the server and exchanges a
     * request, or finds no service. Slirp can report the latter as either
     * ECONNREFUSED or ETIMEDOUT depending on the boot device and timing. */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario net: stream socket failed, errno %d", errno);
        return false;
    }
    if (connect(fd, (struct sockaddr *)&host, sizeof(host)) != 0) {
        if (errno != ECONNREFUSED && errno != ETIMEDOUT) {
            LOG_ERROR(LOG_SCOPE, "scenario net: connect failed, errno %d", errno);
            return false;
        }
    } else {
        struct sockaddr_in peer;
        struct sockaddr_in me;
        socklen_t peer_len = sizeof(peer);
        socklen_t me_len = sizeof(me);
        memset(&peer, 0, sizeof(peer));
        memset(&me, 0, sizeof(me));
        if (getpeername(fd, (struct sockaddr *)&peer, &peer_len) != 0 || peer_len != sizeof(peer) ||
            peer.sin_addr.s_addr != host.sin_addr.s_addr || peer.sin_port != host.sin_port) {
            LOG_ERROR(LOG_SCOPE, "scenario net: peer address wrong, errno %d", errno);
            return false;
        }
        if (getsockname(fd, (struct sockaddr *)&me, &me_len) != 0 || me_len != sizeof(me) ||
            me.sin_addr.s_addr != status.ip || me.sin_port == 0) {
            LOG_ERROR(LOG_SCOPE, "scenario net: local address wrong, errno %d", errno);
            return false;
        }

        static const char request[] = "GET /hello.txt HTTP/1.0\r\n\r\n";
        if (send(fd, request, sizeof(request) - 1, 0) != (ssize_t)(sizeof(request) - 1)) {
            LOG_ERROR(LOG_SCOPE, "scenario net: send failed, errno %d", errno);
            return false;
        }
        /* recv blocks until data arrives, then answers 0 at the end. */
        ssize_t total = 0;
        for (;;) {
            ssize_t n = recv(fd, response + total, sizeof(response) - 1 - (size_t)total, 0);
            if (n < 0) {
                LOG_ERROR(LOG_SCOPE, "scenario net: receive failed, errno %d", errno);
                return false;
            }
            if (n == 0)
                break;
            total += n;
        }
        response[total] = '\0';
        if (strncmp(response, "HTTP/1.", 7) != 0 || strstr(response, "200") == NULL) {
            LOG_ERROR(LOG_SCOPE, "scenario net: unexpected status line, %d bytes", (int)total);
            return false;
        }
        if (shutdown(fd, SHUT_RDWR) != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario net: shutdown failed, errno %d", errno);
            return false;
        }
    }
    close(fd);

    /* A non-blocking connect answers EINPROGRESS at once; poll then says
     * the socket is writable (connected) or in error, and SO_ERROR names
     * the outcome once. */
    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario net: nonblocking socket failed, errno %d", errno);
        return false;
    }
    errno = 0;
    if (connect(fd, (struct sockaddr *)&host, sizeof(host)) != 0 && errno != EINPROGRESS) {
        LOG_ERROR(LOG_SCOPE, "scenario net: nonblocking connect failed, errno %d", errno);
        return false;
    }
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    /* Connected: writable. Refused or timed out: error and hangup. Native
     * process-event wakeups may also return a spurious empty result, so retry
     * those with the same bounded per-call timeout. */
    bool poll_ready = false;
    for (unsigned int attempt = 0; attempt < 4; attempt++) {
        pfd.revents = 0;
        const int result = poll(&pfd, 1, 5000);
        if (result > 0 && (pfd.revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            poll_ready = true;
            break;
        }
        if (result < 0 && errno != EINTR)
            break;
    }
    if (!poll_ready) {
        LOG_ERROR(LOG_SCOPE, "scenario net: poll revents %d", pfd.revents);
        return false;
    }
    int error = -1;
    socklen_t option_len = sizeof(error);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &option_len) != 0 ||
        (error != 0 && error != ECONNREFUSED && error != ETIMEDOUT)) {
        LOG_ERROR(LOG_SCOPE, "scenario net: pending error %d, errno %d", error, errno);
        return false;
    }
    const int outcome = error;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &option_len) != 0 || error != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario net: the pending error was not cleared, now %d", error);
        return false;
    }
    /* Not blocking either way: a connected socket takes a byte, a refused
     * one reports that it has no connection. */
    errno = 0;
    const ssize_t sent = send(fd, "x", 1, MSG_NOSIGNAL);
    if ((outcome == 0 && sent != 1) || (outcome != 0 && (sent != -1 || errno == EAGAIN))) {
        LOG_ERROR(LOG_SCOPE, "scenario net: nonblocking send answered %d, errno %d", (int)sent, errno);
        return false;
    }
    close(fd);

    /* A datagram socket: a receive timeout, and close() closing it. */
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario net: datagram socket failed, errno %d", errno);
        return false;
    }
    struct timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = 100000;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario net: receive timeout rejected, errno %d", errno);
        return false;
    }
    errno = 0;
    if (recv(fd, response, sizeof(response), 0) != -1 || errno != EAGAIN) {
        LOG_ERROR(LOG_SCOPE, "scenario net: the datagram timeout did not fire, errno %d", errno);
        return false;
    }
    /* Nothing listens there: the send still leaves (UDP is connectionless). */
    struct sockaddr_in discard = host;
    discard.sin_port = htons(9);
    if (sendto(fd, "x", 1, 0, (struct sockaddr *)&discard, sizeof(discard)) != 1) {
        LOG_ERROR(LOG_SCOPE, "scenario net: datagram send failed, errno %d", errno);
        return false;
    }
    close(fd);

    /* A listener: bind, listen, its name, a non-blocking accept with nothing
     * waiting, and close. */
    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = status.ip;
    local.sin_port = 0;
    socklen_t local_len = sizeof(local);
    if (fd < 0 || bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0 || listen(fd, 4) != 0 ||
        getsockname(fd, (struct sockaddr *)&local, &local_len) != 0 || local.sin_port == 0) {
        LOG_ERROR(LOG_SCOPE, "scenario net: listener setup failed, errno %d", errno);
        return false;
    }
    int accept_flag = 0;
    socklen_t flag_len = sizeof(accept_flag);
    if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accept_flag, &flag_len) != 0 || accept_flag != 1) {
        LOG_ERROR(LOG_SCOPE, "scenario net: the listener does not report accepting, flag %d", accept_flag);
        return false;
    }
    errno = 0;
    if (accept(fd, NULL, NULL) != -1 || errno != EAGAIN) {
        LOG_ERROR(LOG_SCOPE, "scenario net: a nonblocking listener did not answer EAGAIN, errno %d", errno);
        return false;
    }
    close(fd);
    return true;
}

/* ---- curl: the HTTP-only upstream client against the smoke-net endpoints. */

#define CURL_PROCESS_TIMEOUT_MS 20000
#define CURL_REAP_TIMEOUT_MS 2000
#define CURL_CAPTURE_LIMIT 8192
#define CURL_LARGE_BYTES (256 * 257)

static const char curl_program[] = "/bin/curl.elf";
static bool g_curl_skipped;

static int64_t curl_monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* Curl's own transfer deadlines do not bound process creation, a stalled
 * exec, or a broken wait. Keep the parent bounded too, and always reap a
 * child before returning. */
static bool curl_run(const char *name, char *const argv[], int expected_status, char *output, size_t capacity,
                     size_t *output_len)
{
    int descriptors[2];
    *output_len = 0;
    if (capacity == 0 || pipe(descriptors) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: %s capture setup failed, errno %d", name, errno);
        return false;
    }

    const pid_t child = fork();
    if (child == 0) {
        close(descriptors[0]);
        if (dup2(descriptors[1], STDOUT_FILENO) < 0 || dup2(descriptors[1], STDERR_FILENO) < 0)
            _exit(126);
        if (descriptors[1] > STDERR_FILENO)
            close(descriptors[1]);
        execv(curl_program, argv);
        _exit(127);
    }
    close(descriptors[1]);
    if (child < 0) {
        close(descriptors[0]);
        LOG_ERROR(LOG_SCOPE, "scenario curl: %s fork failed, errno %d", name, errno);
        return false;
    }

    bool ok = true;
    bool reaped = false;
    bool eof = false;
    bool overflow = false;
    int status = 0;
    size_t used = 0;
    const int64_t started = curl_monotonic_ms();
    if (started < 0)
        ok = false;

    while (ok && (!reaped || !eof)) {
        const int64_t now = curl_monotonic_ms();
        if (now < 0 || now - started >= CURL_PROCESS_TIMEOUT_MS) {
            LOG_ERROR(LOG_SCOPE, "scenario curl: %s exceeded its process deadline", name);
            ok = false;
            break;
        }

        if (!eof) {
            struct pollfd pfd = {.fd = descriptors[0], .events = POLLIN, .revents = 0};
            const int polled = poll(&pfd, 1, 50);
            if (polled < 0 && errno != EINTR) {
                LOG_ERROR(LOG_SCOPE, "scenario curl: %s output poll failed, errno %d", name, errno);
                ok = false;
                break;
            }
            if (polled > 0 && (pfd.revents & POLLNVAL) != 0) {
                LOG_ERROR(LOG_SCOPE, "scenario curl: %s output descriptor became invalid", name);
                ok = false;
                break;
            }
            if (polled > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                uint8_t buffer[512];
                const ssize_t got = zlib_read_some(descriptors[0], buffer, sizeof(buffer));
                if (got < 0) {
                    LOG_ERROR(LOG_SCOPE, "scenario curl: %s output read failed, errno %d", name, errno);
                    ok = false;
                    break;
                }
                if (got == 0) {
                    eof = true;
                } else {
                    const size_t available = capacity - 1 - used;
                    const size_t copied = (size_t)got < available ? (size_t)got : available;
                    memcpy(output + used, buffer, copied);
                    used += copied;
                    if (copied != (size_t)got)
                        overflow = true;
                }
            }
        }

        if (!reaped) {
            const pid_t waited = waitpid(child, &status, WNOHANG);
            if (waited == child) {
                reaped = true;
            } else if (waited < 0 && errno != EINTR) {
                LOG_ERROR(LOG_SCOPE, "scenario curl: %s wait failed, errno %d", name, errno);
                ok = false;
                break;
            }
        }
        if (eof && !reaped)
            sleep_ms(2);
    }

    if (!reaped) {
        (void)kill(child, SIGKILL);
        const int64_t reap_started = curl_monotonic_ms();
        while (!reaped && reap_started >= 0) {
            const pid_t waited = waitpid(child, &status, WNOHANG);
            if (waited == child) {
                reaped = true;
                break;
            }
            if (waited < 0 && errno != EINTR)
                break;
            const int64_t now = curl_monotonic_ms();
            if (now < 0 || now - reap_started >= CURL_REAP_TIMEOUT_MS)
                break;
            sleep_ms(2);
        }
        if (!reaped) {
            LOG_ERROR(LOG_SCOPE, "scenario curl: %s child could not be reaped", name);
            ok = false;
        }
    }
    close(descriptors[0]);
    output[used] = '\0';
    *output_len = used;

    if (overflow) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: %s output exceeded %u bytes", name, (unsigned int)(capacity - 1));
        ok = false;
    }
    if (reaped && (!WIFEXITED(status) || WEXITSTATUS(status) != expected_status)) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: %s status was %x, expected exit %d; output: %s", name, status,
                  expected_status, output);
        ok = false;
    }
    return ok && reaped;
}

static bool curl_request(const char *name, int expected_status, const char *url, char *const options[], char *output,
                         size_t capacity, size_t *output_len)
{
    char *argv[32];
    size_t count = 0;
    argv[count++] = (char *)"curl";
    argv[count++] = (char *)"-q";
    argv[count++] = (char *)"--silent";
    argv[count++] = (char *)"--show-error";
    argv[count++] = (char *)"--noproxy";
    argv[count++] = (char *)"*";
    argv[count++] = (char *)"--connect-timeout";
    argv[count++] = (char *)"3";
    argv[count++] = (char *)"--max-time";
    argv[count++] = (char *)"15";
    for (size_t i = 0; options[i]; i++) {
        if (count + 2 > sizeof(argv) / sizeof(argv[0])) {
            LOG_ERROR(LOG_SCOPE, "scenario curl: %s has too many arguments", name);
            return false;
        }
        argv[count++] = options[i];
    }
    argv[count++] = (char *)url;
    argv[count] = NULL;
    return curl_run(name, argv, expected_status, output, capacity, output_len);
}

static bool curl_version_matches(const char *output)
{
    static const char version[] = "curl 8.24.0 ";
    static const char protocols_expected[] = "Protocols: http";
    const char *protocols = strstr(output, "\nProtocols: ");
    if (protocols)
        protocols++;
    const char *line_end = protocols ? strchr(protocols, '\n') : NULL;
    if (!line_end && protocols)
        line_end = protocols + strlen(protocols);
    return strncmp(output, version, sizeof(version) - 1) == 0 && strstr(output, "libcurl/8.24.0") != NULL &&
           protocols && (size_t)(line_end - protocols) == sizeof(protocols_expected) - 1 &&
           memcmp(protocols, protocols_expected, sizeof(protocols_expected) - 1) == 0 &&
           strstr(output, "https") == NULL && strstr(output, "HTTPS") == NULL;
}

static bool scenario_curl(void)
{
    static const char get_url[] = "http://10.0.2.2:8931/curl/get";
    static const char chunked_url[] = "http://10.0.2.2:8931/curl/chunked";
    static const char redirect_url[] = "http://10.0.2.2:8931/curl/redirect";
    static const char echo_url[] = "http://10.0.2.2:8931/curl/echo";
    static const char large_url[] = "http://10.0.2.2:8931/curl/large";
    static const char notfound_url[] = "http://10.0.2.2:8931/curl/notfound";
    static const char https_url[] = "https://10.0.2.2:8931/curl/get";
    static const char get_body[] = "uniOS-curl-get\n";
    static const char echo_body[] = "uniOS-curl-echo-request\n";
    static const char large_path[] = "/curl-large.bin";
    static const char output_path[] = "/curl-output.txt";
    static char output[CURL_CAPTURE_LIMIT];
    static uint8_t large_expected[CURL_LARGE_BYTES];
    size_t output_len = 0;
    bool ok = false;

    NetStatus status;
    if (net_status(&status) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: network status failed, errno %d", errno);
        return false;
    }
    if (status.nic == NET_NIC_NONE) {
        g_curl_skipped = true;
        return true;
    }
    if (!wait_for_network()) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: the interface did not become configured", 0);
        return false;
    }

    unlink(large_path);
    unlink(output_path);

    char *version_args[] = {(char *)"curl", (char *)"--version", NULL};
    if (!curl_run("version", version_args, 0, output, sizeof(output), &output_len) || !curl_version_matches(output)) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: unexpected HTTP-only version output: %s", output);
        goto out;
    }

    char *get_options[] = {
        (char *)"--user-agent", (char *)"uniOS-curl-smoke/1.0", (char *)"--write-out", (char *)"%{http_code}", NULL,
    };
    if (!curl_request("GET", 0, get_url, get_options, output, sizeof(output), &output_len) ||
        strcmp(output, "uniOS-curl-get\n200") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: GET body or status differs: %s", output);
        goto out;
    }

    char *no_options[] = {NULL};
    if (!curl_request("chunked", 0, chunked_url, no_options, output, sizeof(output), &output_len) ||
        strcmp(output, "uniOS-curl-chunked\n") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: chunked body differs: %s", output);
        goto out;
    }

    char *redirect_options[] = {(char *)"--location", NULL};
    if (!curl_request("redirect", 0, redirect_url, redirect_options, output, sizeof(output), &output_len) ||
        strcmp(output, "uniOS-curl-final\n") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: redirected body differs: %s", output);
        goto out;
    }

    char *echo_options[] = {
        (char *)"--request",
        (char *)"POST",
        (char *)"--header",
        (char *)"X-UniOS-Smoke: curl-echo",
        (char *)"--data-binary",
        (char *)echo_body,
        NULL,
    };
    if (!curl_request("POST echo", 0, echo_url, echo_options, output, sizeof(output), &output_len) ||
        output_len != sizeof(echo_body) - 1 || memcmp(output, echo_body, sizeof(echo_body) - 1) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: POST echo body differs: %s", output);
        goto out;
    }

    for (size_t i = 0; i < sizeof(large_expected); i++)
        large_expected[i] = (uint8_t)i;
    char *large_options[] = {(char *)"--output", (char *)large_path, NULL};
    if (!curl_request("large body", 0, large_url, large_options, output, sizeof(output), &output_len) ||
        output_len != 0 || !zlib_file_matches(large_path, large_expected, sizeof(large_expected))) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: the 65792-byte response differs, errno %d", errno);
        goto out;
    }

    char *file_options[] = {
        (char *)"--user-agent",
        (char *)"uniOS-curl-smoke/1.0",
        (char *)"--write-out",
        (char *)"%{http_code}",
        (char *)"--output",
        (char *)output_path,
        NULL,
    };
    if (!curl_request("output file", 0, get_url, file_options, output, sizeof(output), &output_len) ||
        strcmp(output, "200") != 0 || !zlib_file_matches(output_path, get_body, sizeof(get_body) - 1)) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: output file or status differs: %s", output);
        goto out;
    }

    char *fail_options[] = {(char *)"--fail", NULL};
    if (!curl_request("not found", 22, notfound_url, fail_options, output, sizeof(output), &output_len) ||
        strstr(output, "(22)") == NULL || strstr(output, "404") == NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: --fail did not report the 404 with status 22: %s", output);
        goto out;
    }

    if (!curl_request("HTTPS rejection", 1, https_url, no_options, output, sizeof(output), &output_len) ||
        strcmp(output, "curl: (1) Protocol \"https\" is disabled\n") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario curl: HTTPS was not rejected as unsupported: %s", output);
        goto out;
    }

    ok = true;

out:
    unlink(large_path);
    unlink(output_path);
    return ok;
}

/* ---- sig: a handler runs on the register frame the kernel saved at the
 * raising call. It is called with its signal number when that call returns,
 * and every register the interrupted code held comes back exactly. */

static volatile int g_signal_count;
static volatile int g_signal_last;

/* What signal_raise_preserving read back: rbx, rbp, r12..r15, r10, r8, r9,
 * rdx, then the kill(2) arguments rdi and rsi, then RFLAGS. */
uint64_t g_signal_regs[13];
static const uint64_t k_signal_reg_values[10] = {
    0x1111111111111111ull, 0x1212121212121212ull, 0x1313131313131313ull, 0x1414141414141414ull, 0x1515151515151515ull,
    0x1616161616161616ull, 0x1818181818181818ull, 0x1919191919191919ull, 0x1a1a1a1a1a1a1a1aull, 0x1d1d1d1d1d1d1d1dull,
};

void signal_raise_preserving(int pid, int sig);

/* SA_SIGINFO arguments of the last handler run. */
static volatile int g_signal_info_signo;
static volatile int g_signal_info_code;
static volatile int g_signal_info_pid;
static volatile siginfo_t *g_signal_info;
static volatile ucontext_t *g_signal_ucontext;

static void record_signal(int sig)
{
    g_signal_last = sig;
    g_signal_count++;
}

static void record_signal_info(int sig, siginfo_t *info, void *ucontext)
{
    record_signal(sig);
    g_signal_info_signo = info->si_signo;
    g_signal_info_code = info->si_code;
    g_signal_info_pid = info->si_pid;
    g_signal_info = info;
    g_signal_ucontext = ucontext;
}

/* The write end of the pipe the interrupt scenario reads from. */
static volatile int g_signal_pipe;

/* Puts one byte in that pipe: a handler that changes what its interrupted
 * call finds when it runs again. */
static void feed_pipe(int sig)
{
    (void)sig;
    record_signal(sig);
    (void)write(g_signal_pipe, "x", 1);
}

/* Raises `sig` on the process once the caller has had time to block. */
static void *raise_later(void *arg)
{
    sleep_ms(50);
    kill(getpid(), (int)(intptr_t)arg);
    return NULL;
}

static bool raise_in_a_thread(int sig, pthread_t *thread)
{
    const int rc = pthread_create(thread, NULL, raise_later, (void *)(intptr_t)sig);
    if (rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: pthread_create of the raiser failed: %d", rc);
        return false;
    }
    return true;
}

static volatile int g_signal_worker_ready;
static volatile int g_signal_worker_release;
static volatile int g_signal_worker_setup;
static volatile int g_signal_thread_code;
static volatile int g_signal_thread_pid;
static volatile pthread_t g_signal_handler_tid;

static void record_thread_signal(int sig, siginfo_t *info, void *context)
{
    (void)context;
    g_signal_thread_code = info->si_code;
    g_signal_thread_pid = info->si_pid;
    g_signal_handler_tid = pthread_self();
    record_signal(sig);
}

static void *masked_signal_worker(void *arg)
{
    (void)arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    g_signal_worker_setup = pthread_sigmask(SIG_BLOCK, &set, NULL);
    __atomic_store_n(&g_signal_worker_ready, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&g_signal_worker_release, __ATOMIC_ACQUIRE) == 0)
        sched_yield();
    if (g_signal_worker_setup != 0)
        return NULL;

    sigset_t pending;
    const bool saw_pending = sigpending(&pending) == 0 && sigismember(&pending, SIGUSR2) == 1;
    const int rc = pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    return (void *)(uintptr_t)(saw_pending && rc == 0 ? 1 : 0);
}

static bool join_masked_signal_worker(pthread_t worker, void **result)
{
    __atomic_store_n(&g_signal_worker_release, 1, __ATOMIC_RELEASE);
    return pthread_join(worker, result) == 0;
}

static bool scenario_signal_thread(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = record_thread_signal;
    sa.sa_flags = SA_SIGINFO;
    if (sigaction(SIGUSR2, &sa, NULL) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: SIGUSR2 sigaction failed, errno %d", errno);
        return false;
    }

    sigset_t clear;
    sigemptyset(&clear);
    if (sigprocmask(SIG_SETMASK, &clear, NULL) != 0)
        return false;
    g_signal_worker_ready = 0;
    g_signal_worker_release = 0;
    g_signal_worker_setup = 0;
    g_signal_thread_code = 0;
    g_signal_thread_pid = 0;
    g_signal_handler_tid = 0;

    pthread_t worker;
    const int create_rc = pthread_create(&worker, NULL, masked_signal_worker, NULL);
    if (create_rc != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: masked worker creation failed: %d", create_rc);
        return false;
    }
    for (int i = 0; i < 200 && __atomic_load_n(&g_signal_worker_ready, __ATOMIC_ACQUIRE) == 0; i++)
        sleep_ms(1);
    if (!g_signal_worker_ready || g_signal_worker_setup != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: masked worker setup failed: %d", g_signal_worker_setup);
        (void)join_masked_signal_worker(worker, NULL);
        return false;
    }

    const int before = g_signal_count;
    const int raise_rc = pthread_kill(worker, SIGUSR2);
    sleep_ms(20);
    sigset_t pending;
    const bool main_pending = sigpending(&pending) == 0 && sigismember(&pending, SIGUSR2) == 1;
    if (raise_rc != 0 || g_signal_count != before || main_pending) {
        LOG_ERROR(LOG_SCOPE,
                  "scenario sig: targeted blocked raise ran early: rc %d, handlers %d -> %d, main pending %d", raise_rc,
                  before, g_signal_count, main_pending);
        (void)join_masked_signal_worker(worker, NULL);
        return false;
    }

    void *result = NULL;
    if (!join_masked_signal_worker(worker, &result) || result != (void *)1 || g_signal_count != before + 1 ||
        g_signal_handler_tid != worker || g_signal_thread_code != SI_TKILL || g_signal_thread_pid != getpid()) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: targeted delivery result %p, tid %llu/%llu, code %d, pid %d, handlers %d",
                  result, (unsigned long long)g_signal_handler_tid, (unsigned long long)worker, g_signal_thread_code,
                  g_signal_thread_pid, g_signal_count);
        return false;
    }
    const int mask_error = pthread_sigmask(99, &clear, NULL);
    const int kill_error = pthread_kill(1000000, SIGUSR2);
    if (mask_error != EINVAL || kill_error != ESRCH) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: pthread signal errors are mask %d, kill %d", mask_error, kill_error);
        return false;
    }
    return true;
}

static void *passive_signal_worker(void *arg)
{
    (void)arg;
    __atomic_store_n(&g_signal_worker_ready, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&g_signal_worker_release, __ATOMIC_ACQUIRE) == 0)
        sched_yield();
    return (void *)1;
}

static bool scenario_process_signal_fallback(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = record_thread_signal;
    sa.sa_flags = SA_SIGINFO;
    if (sigaction(SIGUSR2, &sa, NULL) != 0)
        return false;

    g_signal_worker_ready = 0;
    g_signal_worker_release = 0;
    g_signal_handler_tid = 0;
    g_signal_thread_code = 0;
    g_signal_thread_pid = 0;
    pthread_t worker;
    const int create_rc = pthread_create(&worker, NULL, passive_signal_worker, NULL);
    if (create_rc != 0)
        return false;
    for (int i = 0; i < 200 && __atomic_load_n(&g_signal_worker_ready, __ATOMIC_ACQUIRE) == 0; i++)
        sleep_ms(1);
    if (!g_signal_worker_ready) {
        (void)join_masked_signal_worker(worker, NULL);
        return false;
    }

    // The leader blocks what the only other member leaves deliverable.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    const int mask_rc = sigprocmask(SIG_BLOCK, &set, NULL);
    const int before = g_signal_count;
    const int raise_rc = kill(getpid(), SIGUSR2);
    sleep_ms(20);
    sigset_t pending;
    const int pending_rc = sigpending(&pending);
    const bool main_pending = pending_rc == 0 && sigismember(&pending, SIGUSR2) == 1;
    const int delivered = g_signal_count;
    const pthread_t handler_tid = g_signal_handler_tid;
    const int code = g_signal_thread_code;
    const int sender = g_signal_thread_pid;
    (void)sigprocmask(SIG_UNBLOCK, &set, NULL);
    void *result = NULL;
    const bool joined = join_masked_signal_worker(worker, &result);

    if (mask_rc != 0 || raise_rc != 0 || pending_rc != 0 || main_pending || delivered != before + 1 ||
        handler_tid != worker || code != SI_USER || sender != getpid() || !joined || result != (void *)1) {
        LOG_ERROR(LOG_SCOPE,
                  "scenario sig: process fallback mask %d raise %d pending %d/%d handlers %d -> %d tid %llu/%llu",
                  mask_rc, raise_rc, pending_rc, main_pending, before, delivered, (unsigned long long)handler_tid,
                  (unsigned long long)worker);
        return false;
    }
    return true;
}

static volatile uint64_t g_alt_outer_rsp;
static volatile uint64_t g_alt_nested_rsp;
static volatile int g_alt_count;
static volatile int g_alt_errors;

static void alternate_stack_handler(int sig)
{
    uint64_t rsp = 0;
    __asm__ __volatile__("movq %%rsp, %0" : "=r"(rsp));
    if (sig == SIGUSR1)
        g_alt_outer_rsp = rsp;
    else
        g_alt_nested_rsp = rsp;
    g_alt_count++;

    stack_t current;
    if (sigaltstack(NULL, &current) != 0 || (current.ss_flags & SS_ONSTACK) == 0)
        g_alt_errors++;
    if (sig == SIGUSR1) {
        stack_t disabled = {.ss_sp = NULL, .ss_flags = SS_DISABLE, .ss_size = 0};
        errno = 0;
        if (sigaltstack(&disabled, NULL) != -1 || errno != EPERM)
            g_alt_errors++;
        if (kill(getpid(), SIGUSR2) != 0)
            g_alt_errors++;
        if (sigaltstack(NULL, &current) != 0 || (current.ss_flags & SS_ONSTACK) == 0)
            g_alt_errors++;
    }
}

static void *alternate_stack_worker(void *arg)
{
    (void)arg;
    stack_t current;
    if (sigaltstack(NULL, &current) != 0 || (current.ss_flags & SS_DISABLE) == 0)
        return (void *)1;
    return NULL;
}

static bool scenario_sigaltstack(void)
{
    const size_t stack_size = 16384;
    void *memory = mmap(NULL, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return false;
    bool ok = false;
    stack_t current;
    if (sigaltstack(NULL, &current) != 0 || (current.ss_flags & SS_DISABLE) == 0)
        goto out;

    stack_t next = {.ss_sp = memory, .ss_flags = 0, .ss_size = MINSIGSTKSZ - 1};
    errno = 0;
    if (sigaltstack(&next, NULL) != -1 || errno != EINVAL)
        goto out;
    next.ss_size = stack_size;
    if (sigaltstack(&next, NULL) != 0)
        goto out;

    pthread_t worker;
    if (pthread_create(&worker, NULL, alternate_stack_worker, NULL) != 0)
        goto out;
    void *worker_result = NULL;
    if (pthread_join(worker, &worker_result) != 0 || worker_result != NULL)
        goto out;

    const pid_t child = fork();
    if (child < 0)
        goto out;
    if (child == 0) {
        stack_t inherited;
        _exit(sigaltstack(NULL, &inherited) == 0 && inherited.ss_sp == memory && inherited.ss_size == stack_size &&
                      (inherited.ss_flags & SS_ONSTACK) == 0
                  ? 0
                  : 1);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        goto out;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = alternate_stack_handler;
    sa.sa_flags = SA_ONSTACK;
    if (sigaction(SIGUSR1, &sa, NULL) != 0 || sigaction(SIGUSR2, &sa, NULL) != 0)
        goto out;
    g_alt_outer_rsp = 0;
    g_alt_nested_rsp = 0;
    g_alt_count = 0;
    g_alt_errors = 0;
    if (kill(getpid(), SIGUSR1) != 0 || g_alt_count != 2 || g_alt_errors != 0)
        goto out;
    const uint64_t base = (uint64_t)(uintptr_t)memory;
    if (g_alt_outer_rsp < base || g_alt_outer_rsp >= base + stack_size || g_alt_nested_rsp < base ||
        g_alt_nested_rsp >= base + stack_size || g_alt_nested_rsp == g_alt_outer_rsp)
        goto out;
    if (sigaltstack(NULL, &current) != 0 || (current.ss_flags & SS_ONSTACK) != 0 || current.ss_sp != memory ||
        current.ss_size != stack_size)
        goto out;
    next.ss_flags = SS_DISABLE;
    if (sigaltstack(&next, NULL) != 0 || sigaltstack(NULL, &current) != 0 || (current.ss_flags & SS_DISABLE) == 0)
        goto out;
    ok = true;

out:
    next.ss_sp = memory;
    next.ss_flags = SS_DISABLE;
    next.ss_size = 0;
    (void)sigaltstack(&next, NULL);
    struct sigaction reset;
    memset(&reset, 0, sizeof(reset));
    (void)sigaction(SIGUSR1, &reset, NULL);
    (void)sigaction(SIGUSR2, &reset, NULL);
    (void)munmap(memory, stack_size);
    return ok;
}

static bool scenario_signal(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = record_signal;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: sigaction failed, errno %d", errno);
        return false;
    }

    /* The handler runs when the raising call returns, before this code
     * resumes, with the signal number as its argument. */
    const pid_t self = getpid();
    if (kill(self, SIGUSR1) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: kill failed, errno %d", errno);
        return false;
    }
    if (g_signal_count != 1 || g_signal_last != SIGUSR1) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: %d handlers ran, the last for signal %d", g_signal_count, g_signal_last);
        return false;
    }

    /* Fork preserves the caught disposition and the copied handler remains
     * callable in the child. */
    const pid_t inherited_child = fork();
    if (inherited_child == 0) {
        struct sigaction inherited;
        if (sigaction(SIGUSR1, NULL, &inherited) != 0 || inherited.sa_handler != record_signal)
            _exit(90);
        if (kill(getpid(), SIGUSR1) != 0)
            _exit(91);
        _exit(g_signal_count == 2 && g_signal_last == SIGUSR1 ? 0 : 92);
    }
    if (inherited_child < 0)
        return false;
    int inherited_status = 0;
    if (waitpid(inherited_child, &inherited_status, 0) != inherited_child || !WIFEXITED(inherited_status) ||
        WEXITSTATUS(inherited_status) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: fork did not preserve the handler, status %d", inherited_status);
        return false;
    }

    /* Known values in every general register across the raising call. */
    signal_raise_preserving(self, SIGUSR1);
    if (g_signal_count != 2) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: %d handlers ran after the second raise, expected 2", g_signal_count);
        return false;
    }
    for (int i = 0; i < 10; i++) {
        if (g_signal_regs[i] != k_signal_reg_values[i]) {
            LOG_ERROR(LOG_SCOPE, "scenario sig: register %d came back 0x%llx, expected 0x%llx", i,
                      (unsigned long long)g_signal_regs[i], (unsigned long long)k_signal_reg_values[i]);
            return false;
        }
    }
    if (g_signal_regs[10] != (uint64_t)self || g_signal_regs[11] != SIGUSR1) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: the kill arguments came back as %lld and %lld",
                  (long long)g_signal_regs[10], (long long)g_signal_regs[11]);
        return false;
    }
    /* Flags are part of the frame. The kernel runs a handler with the
     * direction flag clear and must hand the set one back, and user mode
     * always runs with interrupts enabled. */
    if ((g_signal_regs[12] & 0x600) != 0x600) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: RFLAGS came back 0x%llx, expected DF and IF set",
                  (unsigned long long)g_signal_regs[12]);
        return false;
    }

    /* An SA_SIGINFO handler also gets how the signal was raised and the
     * context it interrupted. */
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = record_signal_info;
    sa.sa_flags = SA_SIGINFO;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: SA_SIGINFO sigaction failed, errno %d", errno);
        return false;
    }
    if (kill(self, SIGUSR1) != 0 || g_signal_count != 3) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: %d handlers ran after the SA_SIGINFO raise, expected 3", g_signal_count);
        return false;
    }
    if (g_signal_info_signo != SIGUSR1 || g_signal_info_code != SI_USER || g_signal_info_pid != self ||
        g_signal_info == NULL || g_signal_ucontext == NULL || g_signal_ucontext->uc_mcontext.gregs[REG_RIP] == 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: SA_SIGINFO arguments are signo %d, code %d, pid %d, info %p, ucontext %p",
                  g_signal_info_signo, g_signal_info_code, g_signal_info_pid, (const void *)g_signal_info,
                  (const void *)g_signal_ucontext);
        return false;
    }

    /* A blocked signal stays pending until its mask is removed. The
     * unmaskable signals and bits outside NSIG silently leave the mask. */
    sigset_t set, old, pending;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGKILL);
    sigaddset(&set, SIGSTOP);
    if (sigprocmask(SIG_SETMASK, &set, &old) != 0 || sigismember(&old, SIGUSR1) != 0 ||
        sigprocmask(SIG_SETMASK, NULL, &old) != 0 || sigismember(&old, SIGUSR1) != 1 ||
        sigismember(&old, SIGKILL) != 0 || sigismember(&old, SIGSTOP) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: sigprocmask did not install exactly SIGUSR1, errno %d", errno);
        return false;
    }
    if (kill(self, SIGUSR1) != 0 || g_signal_count != 3 || sigpending(&pending) != 0 ||
        sigismember(&pending, SIGUSR1) != 1) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: the blocked signal is not pending, handlers %d, errno %d", g_signal_count,
                  errno);
        return false;
    }
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    if (sigprocmask(SIG_UNBLOCK, &set, &old) != 0 || g_signal_count != 4 || sigpending(&pending) != 0 ||
        sigismember(&pending, SIGUSR1) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: unblock did not deliver exactly once, handlers %d, errno %d",
                  g_signal_count, errno);
        return false;
    }
    sigfillset(&pending);
    sigdelset(&pending, SIGUSR2);
    errno = 0;
    if (sigismember(&pending, SIGUSR1) != 1 || sigismember(&pending, SIGUSR2) != 0 || sigaddset(&set, NSIG) != -1 ||
        errno != EINVAL) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: sigset operations are inconsistent, errno %d", errno);
        return false;
    }

    /* A blocking call interrupted by a handler reports EINTR. With
     * SA_RESTART it runs again instead, and here finds the byte the handler
     * put in the pipe. */
    int fds[2];
    if (pipe(fds) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: pipe failed, errno %d", errno);
        return false;
    }
    g_signal_pipe = fds[1];
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = feed_pipe;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: sigaction failed, errno %d", errno);
        return false;
    }
    pthread_t raiser;
    if (!raise_in_a_thread(SIGUSR1, &raiser)) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    char byte = 0;
    errno = 0;
    ssize_t got = read(fds[0], &byte, 1);
    if (got != -1 || errno != EINTR) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: the interrupted read answered %d with errno %d, expected EINTR", (int)got,
                  errno);
        return false;
    }
    (void)pthread_join(raiser, NULL);
    /* The handler's byte is still waiting: the interrupted read moved nothing. */
    got = read(fds[0], &byte, 1);
    if (got != 1 || byte != 'x') {
        LOG_ERROR(LOG_SCOPE, "scenario sig: the byte the handler wrote is %d bytes, 0x%x", (int)got, byte);
        return false;
    }

    sa.sa_flags = SA_RESTART;
    if (sigaction(SIGUSR1, &sa, NULL) != 0 || !raise_in_a_thread(SIGUSR1, &raiser)) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: SA_RESTART setup failed, errno %d", errno);
        return false;
    }
    errno = 0;
    got = read(fds[0], &byte, 1);
    if (got != 1 || byte != 'x') {
        LOG_ERROR(LOG_SCOPE, "scenario sig: the restarted read answered %d with errno %d, expected the byte", (int)got,
                  errno);
        return false;
    }
    (void)pthread_join(raiser, NULL);
    close(fds[0]);
    close(fds[1]);

    if (!scenario_signal_thread() || !scenario_process_signal_fallback() || !scenario_sigaltstack())
        return false;

    /* The default disposition: a child killed by a signal reports that
     * signal through wait, not an exit code. */
    const pid_t child = fork();
    if (child == 0) {
        kill(getpid(), SIGKILL);
        /* Not reached: a death by SIGKILL is the only acceptable outcome. */
        _exit(3);
    }
    if (child < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: fork failed, errno %d", errno);
        return false;
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
        LOG_ERROR(LOG_SCOPE, "scenario sig: the killed child's wait status is %d", status);
        return false;
    }
    return true;
}

/* ---- fault: synchronous CPU exceptions reach SA_SIGINFO handlers. ------- */

static volatile int g_fault_count;
static volatile int g_fault_codes[3];
static volatile uint64_t g_fault_addresses[3];
static volatile uint64_t g_fault_rips[3];
static volatile uint64_t g_fault_cr2[3];
static void *g_fault_page;

static int record_fault(siginfo_t *info, ucontext_t *context)
{
    const int index = g_fault_count;
    if (index >= 3)
        _exit(90);
    g_fault_codes[index] = info->si_code;
    g_fault_addresses[index] = (uint64_t)(uintptr_t)info->si_addr;
    g_fault_rips[index] = (uint64_t)context->uc_mcontext.gregs[REG_RIP];
    g_fault_cr2[index] = (uint64_t)context->uc_mcontext.gregs[REG_CR2];
    g_fault_count = index + 1;
    return index;
}

static void fault_page_handler(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)record_fault(info, (ucontext_t *)context);
    if (info->si_addr != g_fault_page)
        _exit(91);
    // The faulting store runs again after sigreturn, now over a RW page.
    if (mprotect(g_fault_page, 4096, PROT_READ | PROT_WRITE) != 0)
        _exit(92);
}

static void fault_skip2_handler(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)record_fault(info, (ucontext_t *)context);
    // ud2 and div ecx are both two bytes. Resume at the next instruction.
    ((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP] += 2;
}

static bool scenario_fault(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_flags = SA_SIGINFO;
    sa.sa_sigaction = fault_page_handler;
    if (sigaction(SIGSEGV, &sa, NULL) != 0)
        return false;
    sa.sa_sigaction = fault_skip2_handler;
    if (sigaction(SIGILL, &sa, NULL) != 0 || sigaction(SIGFPE, &sa, NULL) != 0)
        return false;

    g_fault_count = 0;
    g_fault_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_fault_page == MAP_FAILED)
        return false;
    if (mprotect(g_fault_page, 4096, PROT_NONE) != 0) {
        (void)munmap(g_fault_page, 4096);
        return false;
    }

    *(volatile uint64_t *)g_fault_page = 0x2a;
    const uint64_t stored = *(volatile uint64_t *)g_fault_page;
    (void)munmap(g_fault_page, 4096);

    __asm__ volatile("ud2");
    __asm__ volatile("movl $1, %%eax\n\t"
                     "movl $0, %%ecx\n\t"
                     "divl %%ecx"
                     :
                     :
                     : "eax", "ecx", "edx");

    if (g_fault_count != 3 || g_fault_codes[0] != SEGV_ACCERR || g_fault_codes[1] != ILL_ILLOPC ||
        g_fault_codes[2] != FPE_INTDIV || g_fault_addresses[0] != (uint64_t)(uintptr_t)g_fault_page ||
        g_fault_cr2[0] != g_fault_addresses[0] || g_fault_addresses[1] != g_fault_rips[1] ||
        g_fault_addresses[2] != g_fault_rips[2] || stored != 0x2a) {
        LOG_ERROR(LOG_SCOPE, "scenario fault: count %d codes %d/%d/%d addresses %llx/%llx/%llx stored %llu",
                  g_fault_count, g_fault_codes[0], g_fault_codes[1], g_fault_codes[2],
                  (unsigned long long)g_fault_addresses[0], (unsigned long long)g_fault_addresses[1],
                  (unsigned long long)g_fault_addresses[2], (unsigned long long)stored);
        return false;
    }

    // Fork preserves caught dispositions. Restore the default explicitly to
    // check that an unhandled fault still terminates through return-to-user.
    const pid_t child = fork();
    if (child == 0) {
        struct sigaction reset;
        memset(&reset, 0, sizeof(reset));
        if (sigaction(SIGSEGV, &reset, NULL) != 0)
            _exit(92);
        *(volatile uint64_t *)0 = 1;
        _exit(93);
    }
    if (child < 0)
        return false;
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV) {
        LOG_ERROR(LOG_SCOPE, "scenario fault: unhandled child status is %d", status);
        return false;
    }
    return true;
}

/* ---- child: a process reports its final state to its parent. ------------ */

static volatile int g_sigchld_count;
static volatile int g_sigchld_codes[6];
static volatile int g_sigchld_pids[6];
static volatile int g_sigchld_statuses[6];

static void record_sigchld(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)context;
    const int index = g_sigchld_count;
    if (index >= 6) {
        LOG_ERROR(LOG_SCOPE, "SIGCHLD recorder overflow for pid %d", info->si_pid);
        _exit(94);
    }
    g_sigchld_codes[index] = info->si_code;
    g_sigchld_pids[index] = info->si_pid;
    g_sigchld_statuses[index] = info->si_status;
    g_sigchld_count = index + 1;
}

static pid_t wait_for_child(pid_t child, int *status)
{
    for (;;) {
        const pid_t got = waitpid(child, status, 0);
        if (got >= 0 || errno != EINTR)
            return got;
    }
}

static pid_t wait_for_child_options(pid_t child, int *status, int options)
{
    for (;;) {
        const pid_t got = waitpid(child, status, options);
        if (got >= 0 || errno != EINTR)
            return got;
    }
}

static pid_t wait_for_selector_options(pid_t selector, int *status, int options)
{
    for (int attempt = 0; attempt < 200; attempt++) {
        const pid_t got = waitpid(selector, status, options | WNOHANG);
        if (got != 0)
            return got;
        sleep_ms(2);
    }
    errno = ETIMEDOUT;
    return -1;
}

static pid_t wait_for_selector(pid_t selector, int *status)
{
    return wait_for_selector_options(selector, status, 0);
}

static bool wait_for_autoreap(pid_t child)
{
    int status = 0;
    for (int attempt = 0; attempt < 200; attempt++) {
        errno = 0;
        const pid_t got = waitpid(child, &status, WNOHANG);
        if (got == -1 && errno == ECHILD)
            return true;
        if (got < 0 && errno != EINTR)
            return false;
        sleep_ms(2);
    }
    return false;
}

static void *sigchld_worker(void *arg)
{
    (void)arg;
    return NULL;
}

static bool scenario_sigchld(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = record_sigchld;
    sa.sa_flags = SA_SIGINFO;
    if (sigaction(SIGCHLD, &sa, NULL) != 0)
        return false;
    g_sigchld_count = 0;

    const pid_t exited = fork();
    if (exited == 0)
        _exit(42);
    if (exited < 0)
        return false;
    int exit_status = 0;
    if (wait_for_child(exited, &exit_status) != exited)
        return false;

    const pid_t killed = fork();
    if (killed == 0) {
        kill(getpid(), SIGKILL);
        _exit(95);
    }
    if (killed < 0)
        return false;
    int kill_status = 0;
    if (wait_for_child(killed, &kill_status) != killed)
        return false;

    // A worker exiting inside the child is not a process death. Only the
    // final member of that child's group may notify this parent.
    const pid_t threaded = fork();
    if (threaded == 0) {
        pthread_t worker;
        if (pthread_create(&worker, NULL, sigchld_worker, NULL) != 0)
            _exit(96);
        if (pthread_join(worker, NULL) != 0)
            _exit(97);
        _exit(7);
    }
    if (threaded < 0)
        return false;
    int threaded_status = 0;
    if (wait_for_child(threaded, &threaded_status) != threaded)
        return false;

    if (g_sigchld_count != 3 || g_sigchld_pids[0] != exited || g_sigchld_pids[1] != killed ||
        g_sigchld_pids[2] != threaded || g_sigchld_codes[0] != CLD_EXITED || g_sigchld_codes[1] != CLD_KILLED ||
        g_sigchld_codes[2] != CLD_EXITED || g_sigchld_statuses[0] != (42 << 8) || g_sigchld_statuses[1] != SIGKILL ||
        g_sigchld_statuses[2] != (7 << 8) || !WIFEXITED(exit_status) || WEXITSTATUS(exit_status) != 42 ||
        !WIFSIGNALED(kill_status) || WTERMSIG(kill_status) != SIGKILL || !WIFEXITED(threaded_status) ||
        WEXITSTATUS(threaded_status) != 7) {
        LOG_ERROR(LOG_SCOPE, "scenario child: count %d pids %d/%d/%d codes %d/%d/%d statuses %x/%x/%x/%x/%x",
                  g_sigchld_count, g_sigchld_pids[0], g_sigchld_pids[1], g_sigchld_pids[2], g_sigchld_codes[0],
                  g_sigchld_codes[1], g_sigchld_codes[2], g_sigchld_statuses[0], g_sigchld_statuses[1],
                  g_sigchld_statuses[2], exit_status, kill_status, threaded_status);
        return false;
    }

    sa.sa_flags |= SA_NOCLDWAIT;
    if (sigaction(SIGCHLD, &sa, NULL) != 0)
        return false;
    const pid_t discarded = fork();
    if (discarded == 0)
        _exit(9);
    if (discarded < 0)
        return false;
    const bool discarded_autoreaped = wait_for_autoreap(discarded);
    sa.sa_flags &= ~SA_NOCLDWAIT;
    (void)sigaction(SIGCHLD, &sa, NULL);
    if (!discarded_autoreaped || g_sigchld_count != 3) {
        LOG_ERROR(LOG_SCOPE, "scenario child: SA_NOCLDWAIT auto-reap failed, count %d", g_sigchld_count);
        return false;
    }

    struct sigaction ignore;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    if (sigaction(SIGCHLD, &ignore, NULL) != 0)
        return false;
    const pid_t ignored = fork();
    if (ignored == 0)
        _exit(11);
    if (ignored < 0) {
        (void)sigaction(SIGCHLD, &sa, NULL);
        return false;
    }
    const bool ignored_autoreaped = wait_for_autoreap(ignored);
    (void)sigaction(SIGCHLD, &sa, NULL);
    if (!ignored_autoreaped || g_sigchld_count != 3) {
        LOG_ERROR(LOG_SCOPE, "scenario child: SIG_IGN auto-reap failed, count %d", g_sigchld_count);
        return false;
    }
    return true;
}

static bool scenario_wait_selectors(void)
{
    int gate[2] = {-1, -1};
    pid_t children[3] = {-1, -1, -1};
    bool ok = false;
    struct sigaction old_child_action, default_child_action;
    memset(&default_child_action, 0, sizeof(default_child_action));
    if (sigaction(SIGCHLD, &default_child_action, &old_child_action) != 0)
        return false;
    if (pipe(gate) != 0) {
        (void)sigaction(SIGCHLD, &old_child_action, NULL);
        return false;
    }

    for (int i = 0; i < 3; i++) {
        children[i] = fork();
        if (children[i] == 0) {
            char token;
            close(gate[1]);
            (void)read(gate[0], &token, 1);
            _exit(i == 0 ? 33 : 20 + i);
        }
        if (children[i] < 0)
            goto out;
    }
    close(gate[0]);
    gate[0] = -1;

    const pid_t group = children[1];
    if (setpgid(children[1], group) != 0 || setpgid(children[2], group) != 0)
        goto out;

    int status = 0;
    if (waitpid(0, &status, WNOHANG) != 0 || waitpid(-group, &status, WNOHANG) != 0)
        goto out;
    close(gate[1]);
    gate[1] = -1;

    pid_t got = wait_for_selector(0, &status);
    if (got != children[0] || !WIFEXITED(status) || WEXITSTATUS(status) != 33)
        goto out;
    children[0] = -1;

    for (int remaining = 0; remaining < 2; remaining++) {
        got = wait_for_selector(-group, &status);
        if (got == children[1]) {
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 21)
                goto out;
            children[1] = -1;
        } else if (got == children[2]) {
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 22)
                goto out;
            children[2] = -1;
        } else {
            goto out;
        }
    }

    errno = 0;
    if (waitpid(0, &status, WNOHANG) != -1 || errno != ECHILD)
        goto out;
    errno = 0;
    if (waitpid(-group, &status, WNOHANG) != -1 || errno != ECHILD)
        goto out;
    ok = true;

out:
    if (gate[0] >= 0)
        close(gate[0]);
    if (gate[1] >= 0)
        close(gate[1]);
    for (int i = 0; i < 3; i++) {
        if (children[i] > 0)
            (void)kill(children[i], SIGKILL);
    }
    for (int i = 0; i < 3; i++) {
        if (children[i] > 0) {
            int child_status = 0;
            (void)wait_for_child(children[i], &child_status);
        }
    }
    (void)sigaction(SIGCHLD, &old_child_action, NULL);
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario jobs: wait selector failed, errno %d", errno);
    return ok;
}

/* ---- jobs: stop/continue scheduling and wait transitions. -------------- */

static bool scenario_jobctl(void)
{
    if (!scenario_wait_selectors())
        return false;
    g_sigchld_count = 0;
    pid_t child = fork();
    if (child == 0) {
        for (;;)
            (void)pause();
    }
    if (child < 0)
        return false;

    int status = 0;
    if (kill(child, SIGSTOP) != 0 || wait_for_child_options(child, &status, WUNTRACED) != child ||
        !WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP) {
        LOG_ERROR(LOG_SCOPE, "scenario jobs: stop wait failed, status %x errno %d", status, errno);
        return false;
    }
    status = 0;
    if (kill(child, SIGCONT) != 0 || wait_for_child_options(child, &status, WCONTINUED) != child ||
        !WIFCONTINUED(status)) {
        LOG_ERROR(LOG_SCOPE, "scenario jobs: continue wait failed, status %x errno %d", status, errno);
        return false;
    }
    status = 0;
    if (kill(child, SIGKILL) != 0 || wait_for_child(child, &status) != child || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGKILL || g_sigchld_count != 3 || g_sigchld_codes[0] != CLD_STOPPED ||
        g_sigchld_codes[1] != CLD_CONTINUED || g_sigchld_codes[2] != CLD_KILLED) {
        LOG_ERROR(LOG_SCOPE, "scenario jobs: final status %x, SIGCHLD count/codes %d %d/%d/%d", status, g_sigchld_count,
                  g_sigchld_codes[0], g_sigchld_codes[1], g_sigchld_codes[2]);
        return false;
    }

    // SA_NOCLDSTOP suppresses the signal, not the wait event. Continuation
    // and final death still notify normally.
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = record_sigchld;
    sa.sa_flags = SA_SIGINFO | SA_NOCLDSTOP;
    if (sigaction(SIGCHLD, &sa, NULL) != 0)
        return false;

    child = fork();
    if (child == 0) {
        for (;;)
            (void)pause();
    }
    if (child < 0)
        return false;
    status = 0;
    if (kill(child, SIGSTOP) != 0 || wait_for_child_options(child, &status, WUNTRACED) != child ||
        !WIFSTOPPED(status) || g_sigchld_count != 3) {
        LOG_ERROR(LOG_SCOPE, "scenario jobs: SA_NOCLDSTOP still signalled or lost wait, status %x count %d", status,
                  g_sigchld_count);
        return false;
    }
    status = 0;
    if (kill(child, SIGCONT) != 0 || wait_for_child_options(child, &status, WCONTINUED) != child ||
        !WIFCONTINUED(status) || g_sigchld_count != 4 || g_sigchld_codes[3] != CLD_CONTINUED) {
        LOG_ERROR(LOG_SCOPE, "scenario jobs: continued notification failed, status %x count %d", status,
                  g_sigchld_count);
        return false;
    }
    status = 0;
    if (kill(child, SIGKILL) != 0 || wait_for_child(child, &status) != child || !WIFSIGNALED(status) ||
        g_sigchld_count != 5 || g_sigchld_codes[4] != CLD_KILLED) {
        LOG_ERROR(LOG_SCOPE, "scenario jobs: second child exit failed, status %x count %d", status, g_sigchld_count);
        return false;
    }
    return true;
}

/* ---- time: clocks, timed sleep, and signal interruption. ---------------- */

static volatile int g_time_signal_count;

static void record_time_signal(int sig)
{
    (void)sig;
    g_time_signal_count++;
}

static volatile int g_alarm_signal_count;

static void record_alarm_signal(int sig)
{
    (void)sig;
    g_alarm_signal_count++;
}

static bool scenario_itimer(void)
{
    bool ok = false;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = record_alarm_signal;
    g_alarm_signal_count = 0;
    if (sigaction(SIGALRM, &sa, NULL) != 0)
        return false;

    struct itimerval current = {0};
    errno = 0;
    if (getitimer(ITIMER_VIRTUAL, &current) != -1 || errno != ENOSYS) {
        LOG_ERROR(LOG_SCOPE, "scenario time: unsupported CPU timer did not report ENOSYS", 0);
        return false;
    }

    const struct itimerval once = {.it_interval = {0, 0}, .it_value = {0, 30000}};
    struct itimerval previous = {0};
    if (setitimer(ITIMER_REAL, &once, &previous) != 0 || previous.it_value.tv_sec != 0 ||
        previous.it_value.tv_usec != 0 || getitimer(ITIMER_REAL, &current) != 0 || current.it_value.tv_sec != 0 ||
        current.it_value.tv_usec < 0 || current.it_value.tv_usec > 30000) {
        LOG_ERROR(LOG_SCOPE, "scenario time: one-shot timer setup failed, errno %d", errno);
        goto out;
    }

    errno = 0;
    if (pause() != -1 || errno != EINTR || g_alarm_signal_count != 1) {
        LOG_ERROR(LOG_SCOPE, "scenario time: one-shot timer did not interrupt pause, signals %d", g_alarm_signal_count);
        goto out;
    }

    const struct itimerval periodic = {.it_interval = {0, 20000}, .it_value = {0, 20000}};
    if (setitimer(ITIMER_REAL, &periodic, NULL) != 0)
        goto out;
    for (int expected = 2; expected <= 3; expected++) {
        errno = 0;
        if (pause() != -1 || errno != EINTR || g_alarm_signal_count != expected) {
            LOG_ERROR(LOG_SCOPE, "scenario time: periodic timer stopped at %d signals", g_alarm_signal_count);
            goto out;
        }
    }

    const struct itimerval disabled = {0};
    if (setitimer(ITIMER_REAL, &disabled, NULL) != 0 || getitimer(ITIMER_REAL, &current) != 0 ||
        current.it_interval.tv_sec != 0 || current.it_interval.tv_usec != 0 || current.it_value.tv_sec != 0 ||
        current.it_value.tv_usec != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: timer cancellation failed", 0);
        goto out;
    }

    if (alarm(2) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: alarm unexpectedly replaced a live timer", 0);
        goto out;
    }
    const unsigned int remaining = alarm(0);
    const struct timespec settle = {0, 30000000};
    if (remaining < 1 || remaining > 2 || nanosleep(&settle, NULL) != 0 || g_alarm_signal_count != 3) {
        LOG_ERROR(LOG_SCOPE, "scenario time: alarm cancellation or rounding failed, remaining %u signals %d", remaining,
                  g_alarm_signal_count);
        goto out;
    }

    ok = true;
out:
    {
        const struct itimerval disabled = {0};
        (void)setitimer(ITIMER_REAL, &disabled, NULL);
    }
    return ok;
}

__attribute__((noinline)) static void burn_cpu_for_times(void)
{
    for (volatile uint32_t iteration = 0; iteration < 4000000; iteration++)
        __asm__ volatile("");
}

static bool burn_cpu_until_times_advance(struct tms *initial, struct tms *after, clock_t *start, clock_t *after_tick)
{
    *start = times(initial);
    if (*start < 0)
        return false;
    const clock_t initial_self = initial->tms_utime + initial->tms_stime;
    do {
        burn_cpu_for_times();
        *after_tick = times(after);
        if (*after_tick < *start)
            return false;
        const clock_t later_self = after->tms_utime + after->tms_stime;
        if (later_self > initial_self)
            return true;
        // CPU accounting is timer-sampled. Allow ample samples without
        // turning a broken clock into an unbounded test loop.
    } while (*after_tick - *start < 250);
    return false;
}

static bool scenario_process_times(void)
{
    // This scenario owns another child lifecycle, independently of the job
    // tests' fixed-size SIGCHLD transcript.
    g_sigchld_count = 0;
    struct tms initial = {0}, after_self = {0}, after_child = {0};
    clock_t start = 0, after = 0;
    const bool advanced = burn_cpu_until_times_advance(&initial, &after_self, &start, &after);
    const clock_t initial_self = initial.tms_utime + initial.tms_stime;
    const clock_t later_self = after_self.tms_utime + after_self.tms_stime;
    if (!advanced) {
        LOG_ERROR(LOG_SCOPE, "scenario time: process CPU counters did not advance: %lld -> %lld",
                  (long long)initial_self, (long long)later_self);
        return false;
    }

    const pid_t child = fork();
    if (child == 0) {
        struct tms child_initial = {0}, child_after = {0};
        clock_t child_start = 0, child_after_tick = 0;
        _exit(burn_cpu_until_times_advance(&child_initial, &child_after, &child_start, &child_after_tick) ? 0 : 1);
    }
    if (child < 0)
        return false;
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        times(&after_child) < 0)
        return false;
    const clock_t before_children = after_self.tms_cutime + after_self.tms_cstime;
    const clock_t after_children = after_child.tms_cutime + after_child.tms_cstime;
    if (after_children <= before_children || times(NULL) < after) {
        LOG_ERROR(LOG_SCOPE, "scenario time: waited-child CPU counters did not advance: %lld -> %lld",
                  (long long)before_children, (long long)after_children);
        return false;
    }
    return true;
}

// Broken-down time, the local zone and strftime, against known instants.
static bool scenario_civil_time(void)
{
    bool ok = true;
    struct tm tm;
    time_t when = 0;
    gmtime_r(&when, &tm);
    if (tm.tm_year != 70 || tm.tm_mon != 0 || tm.tm_mday != 1 || tm.tm_hour != 0 || tm.tm_min != 0 || tm.tm_sec != 0 ||
        tm.tm_wday != 4 || tm.tm_yday != 0 || tm.tm_isdst != 0 || tm.tm_gmtoff != 0 || strcmp(tm.tm_zone, "UTC") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: gmtime of the epoch is %d-%d-%d %d:%d:%d wday %d yday %d %s", tm.tm_year,
                  tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, tm.tm_wday, tm.tm_yday, tm.tm_zone);
        ok = false;
    }

    // The leap day of 2000, a Tuesday.
    when = 951782400;
    gmtime_r(&when, &tm);
    if (tm.tm_year != 100 || tm.tm_mon != 1 || tm.tm_mday != 29 || tm.tm_wday != 2 || tm.tm_yday != 59) {
        LOG_ERROR(LOG_SCOPE, "scenario time: 2000-02-29 came out as %d-%d-%d wday %d yday %d", tm.tm_year, tm.tm_mon,
                  tm.tm_mday, tm.tm_wday, tm.tm_yday);
        ok = false;
    }

    // Formatting, with a zone offset of one hour.
    tm.tm_hour = 1;
    tm.tm_min = 2;
    tm.tm_sec = 3;
    tm.tm_gmtoff = 3600;
    tm.tm_zone = "CET";
    static const struct
    {
        const char *format;
        const char *want;
    } formats[] = {
        {"%Y-%m-%d %H:%M:%S", "2000-02-29 01:02:03"},
        {"%A %B %e", "Tuesday February 29"},
        {"%a %b %d %C %y %j %u %w", "Tue Feb 29 20 00 060 2 2"},
        {"%s", "951782523"},
        {"%D|%F|%T|%R|%r|%I:%M %p", "02/29/00|2000-02-29|01:02:03|01:02|01:02:03 AM|01:02 AM"},
        {"%V %G %g %U %W", "09 2000 00 09 09"},
        {"%z %Z %% %n%t %Q", "+0100 CET % \n\t %Q"},
    };
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        char text[64];
        const size_t length = strftime(text, sizeof(text), formats[i].format, &tm);
        if (length != strlen(formats[i].want) || strcmp(text, formats[i].want) != 0) {
            LOG_ERROR(LOG_SCOPE, "scenario time: strftime %s gave [%s] not [%s]", formats[i].format, text,
                      formats[i].want);
            ok = false;
        }
    }

    // ISO week years turn over around New Year: Friday 2021-01-01 is week 53
    // of 2020 and Monday 2019-12-30 is week 1 of 2020.
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 121;
    tm.tm_mday = 1;
    tm.tm_yday = 0;
    tm.tm_wday = 5;
    char text[64];
    strftime(text, sizeof(text), "%G-W%V-%u", &tm);
    if (strcmp(text, "2020-W53-5") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: 2021-01-01 is ISO %s", text);
        ok = false;
    }
    tm.tm_year = 119;
    tm.tm_mon = 11;
    tm.tm_mday = 30;
    tm.tm_yday = 363;
    tm.tm_wday = 1;
    strftime(text, sizeof(text), "%G-W%V-%u", &tm);
    when = timegm(&tm);
    if (strcmp(text, "2020-W01-1") != 0 || strftime(text, 4, "%Y", &tm) != 0 ||
        strcmp(asctime(gmtime(&when)), "Mon Dec 30 00:00:00 2019\n") != 0 || difftime(5, 2) != 3.0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: 2019-12-30 is ISO %s and asctime [%s]", text, asctime(gmtime(&when)));
        ok = false;
    }

    // Out-of-range fields normalize.
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 99;
    tm.tm_mon = 11;
    tm.tm_mday = 31;
    tm.tm_hour = 23;
    tm.tm_min = 59;
    tm.tm_sec = 70;
    when = timegm(&tm);
    // 23:59:70 on the last day of 1999 is ten seconds into 2000, a Saturday.
    if (when != 946684810 || tm.tm_year != 100 || tm.tm_mon != 0 || tm.tm_mday != 1 || tm.tm_hour != 0 ||
        tm.tm_min != 0 || tm.tm_sec != 10 || tm.tm_wday != 6) {
        LOG_ERROR(LOG_SCOPE, "scenario time: normalization gave %lld and %d-%d-%d %d:%d:%d wday %d", (long long)when,
                  tm.tm_year, tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, tm.tm_wday);
        ok = false;
    }

    // Zones from TZ: the local hour at noon UTC on 1 July and on 15 January,
    // the offset in January, and the standard offset behind `timezone`.
    struct tm noon;
    memset(&noon, 0, sizeof(noon));
    noon.tm_year = 126;
    noon.tm_mon = 6;
    noon.tm_mday = 1;
    noon.tm_hour = 12;
    const time_t july_noon = timegm(&noon);
    noon.tm_mon = 0;
    noon.tm_mday = 15;
    const time_t january_noon = timegm(&noon);
    static const struct
    {
        const char *tz;
        int july_hour;
        int january_hour;
        int january_offset; // seconds east of UTC
        int std_offset;     // seconds east of UTC
    } zones[] = {
        {"", 12, 12, 0, 0},
        {"UTC", 12, 12, 0, 0},
        {"X", 12, 12, 0, 0},
        {"EST5", 7, 7, -18000, -18000},
        {"JST-9", 21, 21, 32400, 32400},
        {"CET-1:00", 13, 13, 3600, 3600},
        {"<+0530>-5:30", 17, 17, 19800, 19800},
        {"EST5EDT,M3.2.0,M11.1.0", 8, 7, -18000, -18000},
        {"EST5EDT", 8, 7, -18000, -18000},
        {"AEST-10AEDT,M10.1.0,M4.1.0/3", 22, 23, 39600, 36000},
    };
    for (size_t i = 0; i < sizeof(zones) / sizeof(zones[0]); i++) {
        setenv("TZ", zones[i].tz, 1);
        tzset();
        struct tm july;
        struct tm january;
        localtime_r(&july_noon, &july);
        localtime_r(&january_noon, &january);
        if (july.tm_hour != zones[i].july_hour || january.tm_hour != zones[i].january_hour ||
            january.tm_gmtoff != zones[i].january_offset || timezone != -zones[i].std_offset) {
            LOG_ERROR(LOG_SCOPE, "scenario time: TZ=%s gave July %02d:%02d (%ld) January %02d:%02d (%ld), timezone %ld",
                      zones[i].tz, july.tm_hour, july.tm_min, july.tm_gmtoff, january.tm_hour, january.tm_min,
                      january.tm_gmtoff, timezone);
            ok = false;
        }
        // mktime is the inverse, whichever way tm_isdst leans.
        july.tm_isdst = -1;
        january.tm_isdst = -1;
        const time_t july_back = mktime(&july);
        const time_t january_back = mktime(&january);
        if (july_back != july_noon || january_back != january_noon) {
            LOG_ERROR(LOG_SCOPE, "scenario time: mktime under TZ=%s gave %lld and %lld for %lld and %lld", zones[i].tz,
                      (long long)july_back, (long long)january_back, (long long)july_noon, (long long)january_noon);
            ok = false;
        }
    }

    // The US transition itself: 02:00 standard time jumps to 03:00.
    setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1);
    tzset();
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 126;
    tm.tm_mon = 2;
    tm.tm_mday = 8;
    tm.tm_hour = 6;
    tm.tm_min = 59;
    tm.tm_sec = 59;
    when = timegm(&tm);
    struct tm before;
    struct tm after;
    localtime_r(&when, &before);
    when += 1;
    localtime_r(&when, &after);
    if (before.tm_hour != 1 || before.tm_isdst != 0 || strcmp(before.tm_zone, "EST") != 0 || after.tm_hour != 3 ||
        after.tm_isdst != 1 || strcmp(after.tm_zone, "EDT") != 0 || after.tm_gmtoff - before.tm_gmtoff != 3600) {
        LOG_ERROR(LOG_SCOPE, "scenario time: the spring transition gave %02d %s and %02d %s", before.tm_hour,
                  before.tm_zone, after.tm_hour, after.tm_zone);
        ok = false;
    }
    // A wrong daylight hint still finds the real instant.
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 126;
    tm.tm_mon = 0;
    tm.tm_mday = 15;
    tm.tm_hour = 7;
    tm.tm_isdst = 1;
    when = mktime(&tm);
    if (when != january_noon || tm.tm_isdst != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: mktime with a wrong hint gave %lld isdst %d", (long long)when,
                  tm.tm_isdst);
        ok = false;
    }

    // Without TZ the settings choose the zone. Whatever they are, the
    // abbreviations exist and standard time is a whole number of minutes.
    unsetenv("TZ");
    tzset();
    localtime_r(&january_noon, &tm);
    const long standard = tm.tm_gmtoff - (tm.tm_isdst ? 3600 : 0);
    if (tzname[0][0] == '\0' || tzname[1][0] == '\0' || standard % 60 != 0 || standard != -timezone ||
        (daylight == 0) != (tzname[0] == tzname[1])) {
        LOG_ERROR(LOG_SCOPE, "scenario time: the system zone is %s/%s offset %ld daylight %d", tzname[0], tzname[1],
                  tm.tm_gmtoff, daylight);
        ok = false;
    }
    return ok;
}

static bool scenario_time(void)
{
    if (!scenario_process_times())
        return false;
    struct timespec mono_start = {0}, mono_end = {0}, realtime = {0};
    struct timeval wall = {0};
    struct timezone zone = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &mono_start) != 0 || clock_gettime(CLOCK_REALTIME, &realtime) != 0 ||
        gettimeofday(&wall, &zone) != 0 || realtime.tv_sec < 946684800 || realtime.tv_nsec < 0 ||
        realtime.tv_nsec >= 1000000000 || wall.tv_sec < 946684800 || wall.tv_usec < 0 || wall.tv_usec >= 1000000 ||
        zone.tz_minuteswest != 0 || zone.tz_dsttime != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: clock readings or ranges are invalid, errno %d", errno);
        return false;
    }

    const struct timespec short_sleep = {0, 20000000};
    if (nanosleep(&short_sleep, NULL) != 0 || clock_gettime(CLOCK_MONOTONIC, &mono_end) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: the short sleep failed, errno %d", errno);
        return false;
    }
    const uint64_t start_ns = (uint64_t)mono_start.tv_sec * 1000000000ULL + (uint64_t)mono_start.tv_nsec;
    const uint64_t end_ns = (uint64_t)mono_end.tv_sec * 1000000000ULL + (uint64_t)mono_end.tv_nsec;
    if (end_ns < start_ns || end_ns - start_ns < 15000000ULL || end_ns - start_ns > 2000000000ULL) {
        LOG_ERROR(LOG_SCOPE, "scenario time: a 20 ms sleep took %llu ns", (unsigned long long)(end_ns - start_ns));
        return false;
    }

    const struct timespec zero_sleep = {0};
    const struct timespec bad_sleep = {0, 1000000000};
    errno = 0;
    if (nanosleep(&zero_sleep, NULL) != 0 || nanosleep(&bad_sleep, NULL) != -1 || errno != EINVAL ||
        clock_gettime(999, &mono_end) != -1 || errno != EINVAL || gettimeofday(NULL, NULL) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario time: zero or invalid requests are inconsistent, errno %d", errno);
        return false;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = record_time_signal;
    sa.sa_flags = SA_RESTART; // these two waits must still report EINTR
    if (sigaction(SIGUSR1, &sa, NULL) != 0)
        return false;
    g_time_signal_count = 0;

    pthread_t raiser;
    if (!raise_in_a_thread(SIGUSR1, &raiser))
        return false;
    const struct timespec long_sleep = {1, 0};
    struct timespec remaining = {-1, -1};
    errno = 0;
    const int slept = nanosleep(&long_sleep, &remaining);
    const int sleep_errno = errno;
    (void)pthread_join(raiser, NULL);
    if (slept != -1 || sleep_errno != EINTR || remaining.tv_sec < 0 || remaining.tv_nsec < 0 ||
        remaining.tv_nsec >= 1000000000 || (remaining.tv_sec == 0 && remaining.tv_nsec == 0) || remaining.tv_sec > 1 ||
        g_time_signal_count != 1) {
        LOG_ERROR(LOG_SCOPE, "scenario time: interrupted sleep returned %d/%d, remaining %lld.%09ld, signals %d", slept,
                  sleep_errno, (long long)remaining.tv_sec, remaining.tv_nsec, g_time_signal_count);
        return false;
    }

    if (!raise_in_a_thread(SIGUSR1, &raiser))
        return false;
    errno = 0;
    const int paused = pause();
    const int pause_errno = errno;
    (void)pthread_join(raiser, NULL);
    if (paused != -1 || pause_errno != EINTR || g_time_signal_count != 2) {
        LOG_ERROR(LOG_SCOPE, "scenario time: pause returned %d/%d with %d signals", paused, pause_errno,
                  g_time_signal_count);
        return false;
    }

    sigset_t blocked, suspend_mask;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &blocked, NULL) != 0 || !raise_in_a_thread(SIGUSR1, &raiser))
        return false;
    sigemptyset(&suspend_mask);
    errno = 0;
    const int suspended = sigsuspend(&suspend_mask);
    const int suspend_errno = errno;
    (void)pthread_join(raiser, NULL);
    if (sigprocmask(SIG_UNBLOCK, &blocked, NULL) != 0 || suspended != -1 || suspend_errno != EINTR ||
        g_time_signal_count != 3) {
        LOG_ERROR(LOG_SCOPE, "scenario time: sigsuspend returned %d/%d with %d signals", suspended, suspend_errno,
                  g_time_signal_count);
        return false;
    }
    return scenario_itimer() && scenario_civil_time();
}

/* ---- pty: master/slave streams and the line discipline. ----------------- */

static volatile int g_pty_sigint_count;
static volatile int g_pty_sighup_count;
static volatile char g_pty_read_byte;
static char g_pty_io[16384];

static bool pty_read_exact(int fd, void *out, size_t size)
{
    size_t done = 0;
    while (done < size) {
        const int got = read(fd, (char *)out + done, size - done);
        if (got <= 0)
            return false;
        done += (size_t)got;
    }
    return true;
}

static bool pty_write_exact(int fd, const void *data, size_t size)
{
    size_t done = 0;
    while (done < size) {
        const int put = write(fd, (const char *)data + done, size - done);
        if (put <= 0)
            return false;
        done += (size_t)put;
    }
    return true;
}

static bool pty_send_line(int fd, const char *line, uint32_t settle_ms, char *transcript, size_t transcript_capacity,
                          size_t *transcript_len, bool *output)
{
    const size_t length = strlen(line);
    if (!pty_write_exact(fd, line, length)) {
        LOG_ERROR(LOG_SCOPE, "terminal write failed for '%s': errno %d", line, errno);
        return false;
    }
    sleep_ms(settle_ms);
    for (;;) {
        char buf[256];
        const int got = read(fd, buf, sizeof(buf));
        if (got > 0) {
            *output = true;
            if (*transcript_len + (size_t)got < transcript_capacity) {
                memcpy(transcript + *transcript_len, buf, (size_t)got);
                *transcript_len += (size_t)got;
            }
            continue;
        }
        if (got < 0 && errno == EINTR)
            continue;
        break;
    }
    return true;
}

static bool scenario_dash_job_control(void)
{
    int master = -1, slave = -1, pid = -1, status = 0;
    bool output = false, hung_up = false, reaped = false, ok = false;
    static char transcript[65536];
    size_t transcript_len = 0;
    struct winsize ws = {25, 80, 0, 0};
    if (openpty(&master, &slave, NULL, NULL, &ws) != 0)
        return false;

    struct termios tio;
    if (tcgetattr(slave, &tio) != 0)
        goto out;
    tio.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ECHONL);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    const int flags = fcntl(master, F_GETFL);
    if (tcsetattr(slave, TCSANOW, &tio) != 0 || flags < 0 || fcntl(master, F_SETFL, flags | O_NONBLOCK) != 0)
        goto out;

    pid = fork();
    if (pid < 0)
        goto out;
    if (pid == 0) {
        const bool ready = setsid() >= 0 && ioctl(slave, TIOCSCTTY, 0) == 0 && dup2(slave, 0) >= 0 &&
                           dup2(slave, 1) >= 0 && dup2(slave, 2) >= 0;
        close(master);
        if (slave > 2)
            close(slave);
        if (!ready)
            _exit(127);
        execl("/bin/dash.elf", "dash", "-i", (char *)NULL);
        _exit(127);
    }
    close(slave);
    slave = -1;
#define SEND_DASH_LINE(line, delay)                                                                                    \
    pty_send_line(master, line, delay, transcript, sizeof(transcript), &transcript_len, &output)
    if (!SEND_DASH_LINE("/bin/jobtest.elf stop 0 &\n", 150) || !SEND_DASH_LINE("jobs\n", 50) ||
        !SEND_DASH_LINE("bg %1\n", 150) || !SEND_DASH_LINE("/bin/jobtest.elf sleep 300 &\n", 75) ||
        !SEND_DASH_LINE("jobs\n", 50) || !SEND_DASH_LINE("fg %2\n", 500) || !SEND_DASH_LINE("jobs\n", 50) ||
        !SEND_DASH_LINE("exit\n", 0))
        goto out;
#undef SEND_DASH_LINE

    for (int attempt = 0; attempt < 2000 && !hung_up; attempt++) {
        char buffer[256];
        const int got = read(master, buffer, sizeof(buffer));
        if (got > 0) {
            output = true;
            if (transcript_len + (size_t)got < sizeof(transcript)) {
                memcpy(transcript + transcript_len, buffer, (size_t)got);
                transcript_len += (size_t)got;
            }
            continue;
        }
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0 && errno == EAGAIN) {
            sleep_ms(2);
            continue;
        }
        if (got < 0 && errno == EIO) {
            hung_up = true;
            break;
        }
        break;
    }
    for (int attempt = 0; attempt < 500 && !reaped; attempt++) {
        const pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            reaped = true;
            break;
        }
        if (got < 0 && errno != EINTR)
            break;
        sleep_ms(2);
    }
    transcript[transcript_len] = '\0';
    ok = hung_up && output && reaped && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
         strstr(transcript, "Stopped") && strstr(transcript, "Running") && strstr(transcript, "Done") &&
         !strstr(transcript, "can't access tty") && !strstr(transcript, "not found");

out:
    if (slave >= 0)
        close(slave);
    if (master >= 0)
        close(master);
    if (pid > 0 && !reaped) {
        (void)kill(-pid, SIGKILL);
        (void)waitpid(pid, NULL, 0);
    }
    if (!ok) {
        transcript[transcript_len] = '\0';
        LOG_ERROR(LOG_SCOPE, "scenario dash job control: output=%d hangup=%d reaped=%d status=%x bytes=%u", output,
                  hung_up, reaped, status, (unsigned int)transcript_len);
        const char *tail = transcript_len > 1800 ? transcript + transcript_len - 1800 : transcript;
        LOG_ERROR(LOG_SCOPE, "scenario dash job control transcript: %s", tail);
    }
    return ok;
}

static void record_pty_sigint(int sig)
{
    (void)sig;
    g_pty_sigint_count++;
}

static void record_pty_sighup(int sig)
{
    (void)sig;
    g_pty_sighup_count++;
}

static volatile int g_pty_job_signal;
static volatile int g_pty_drain_done;

static void record_pty_job_signal(int sig)
{
    g_pty_job_signal = sig;
}

static int pty_background_read_child(int fd, int mode)
{
    if (setpgid(0, 0) != 0)
        return 70;
    if (mode == 1) {
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGTTIN);
        if (sigprocmask(SIG_BLOCK, &blocked, NULL) != 0)
            return 71;
    } else if (mode == 2) {
        struct sigaction reset;
        memset(&reset, 0, sizeof(reset));
        if (sigaction(SIGTTIN, &reset, NULL) != 0)
            return 72;
    }

    char byte;
    errno = 0;
    const ssize_t got = read(fd, &byte, 1);
    if (mode == 0)
        return got == -1 && errno == EINTR && g_pty_job_signal == SIGTTIN ? 0 : 73;
    if (mode == 1)
        return got == -1 && errno == EIO ? 0 : 74;
    return 75; // The default-stop child must not return from the read.
}

static int pty_background_write_child(int fd, bool blocked)
{
    if (setpgid(0, 0) != 0)
        return 76;
    if (blocked) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGTTOU);
        if (sigprocmask(SIG_BLOCK, &set, NULL) != 0)
            return 77;
    }
    errno = 0;
    const ssize_t put = write(fd, "w", 1);
    if (blocked)
        return put == 1 ? 0 : 78;
    return put == -1 && errno == EINTR && g_pty_job_signal == SIGTTOU ? 0 : 79;
}

static void *pty_drain_reader(void *arg)
{
    const int fd = (int)(intptr_t)arg;
    sleep_ms(20);
    char byte = 0;
    const ssize_t got = read(fd, &byte, 1);
    if (got == 1 && byte == 'd')
        g_pty_drain_done = 1;
    return (void *)(intptr_t)got;
}

static bool pty_job_child_ok(pid_t child)
{
    int status = 0;
    return wait_for_selector(child, &status) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool scenario_pty_job_control(int master, int slave)
{
    const char *stage = "handler setup";
    pid_t child = -1;
    pthread_t reader = 0;
    bool reader_active = false;
    bool actions_saved = false;
    bool child_action_saved = false;
    bool termios_saved = false;
    bool ok = false;
    struct sigaction old_ttin, old_ttou, old_sigchld, action;
    struct termios original;
    memset(&action, 0, sizeof(action));
    if (sigaction(SIGCHLD, &action, &old_sigchld) != 0)
        goto out;
    child_action_saved = true;
    action.sa_handler = record_pty_job_signal;
    if (sigaction(SIGTTIN, &action, &old_ttin) != 0 || sigaction(SIGTTOU, &action, &old_ttou) != 0)
        goto out;
    actions_saved = true;
    if (tcgetattr(slave, &original) != 0)
        goto out;
    termios_saved = true;

    stage = "background read handler";
    g_pty_job_signal = 0;
    child = fork();
    if (child == 0)
        _exit(pty_background_read_child(slave, 0));
    if (child < 0)
        goto out;
    if (!pty_job_child_ok(child))
        goto out;
    child = -1;

    stage = "blocked background read";
    g_pty_job_signal = 0;
    child = fork();
    if (child == 0)
        _exit(pty_background_read_child(slave, 1));
    if (child < 0)
        goto out;
    if (!pty_job_child_ok(child))
        goto out;
    child = -1;

    stage = "default-stop background read";
    child = fork();
    if (child == 0)
        _exit(pty_background_read_child(slave, 2));
    if (child < 0)
        goto out;
    int status = 0;
    if (wait_for_selector_options(child, &status, WUNTRACED) != child || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGTTIN)
        goto out;
    if (kill(child, SIGKILL) != 0 || wait_for_selector(child, &status) != child || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGKILL)
        goto out;
    child = -1;

    stage = "TOSTOP setup";
    struct termios next = original;
    next.c_lflag |= TOSTOP;
    if (tcsetattr(slave, TCSANOW, &next) != 0)
        goto out;

    stage = "background write handler";
    g_pty_job_signal = 0;
    child = fork();
    if (child == 0)
        _exit(pty_background_write_child(slave, false));
    if (child < 0)
        goto out;
    if (!pty_job_child_ok(child))
        goto out;
    child = -1;
    char byte = 0;
    errno = 0;
    if (read(master, &byte, 1) != -1 || errno != EAGAIN)
        goto out;

    stage = "blocked background write";
    g_pty_job_signal = 0;
    child = fork();
    if (child == 0)
        _exit(pty_background_write_child(slave, true));
    if (child < 0)
        goto out;
    if (!pty_job_child_ok(child))
        goto out;
    child = -1;
    if (read(master, &byte, 1) != 1 || byte != 'w')
        goto out;

    stage = "TCSADRAIN";
    if (write(slave, "d", 1) != 1)
        goto out;
    g_pty_drain_done = 0;
    if (pthread_create(&reader, NULL, pty_drain_reader, (void *)(intptr_t)master) != 0)
        goto out;
    reader_active = true;
    if (tcsetattr(slave, TCSADRAIN, &next) != 0 || g_pty_drain_done != 1)
        goto out;
    void *drain_result = NULL;
    if (pthread_join(reader, &drain_result) != 0 || drain_result != (void *)1)
        goto out;
    reader_active = false;
    ok = true;

out:
    if (child > 0) {
        (void)kill(child, SIGKILL);
        (void)wait_for_child(child, &status);
    }
    if (reader_active) {
        (void)pthread_join(reader, NULL);
    }
    if (termios_saved)
        (void)tcsetattr(slave, TCSANOW, &original);
    if (actions_saved) {
        (void)sigaction(SIGTTIN, &old_ttin, NULL);
        (void)sigaction(SIGTTOU, &old_ttou, NULL);
    }
    if (child_action_saved)
        (void)sigaction(SIGCHLD, &old_sigchld, NULL);
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario pty job control: %s failed, errno %d", stage, errno);
    return ok;
}

static void *pty_blocking_reader(void *arg)
{
    char byte = 0;
    const int fd = (int)(intptr_t)arg;
    const int64_t result = read(fd, &byte, 1);
    if (result == 1)
        g_pty_read_byte = byte;
    return (void *)(intptr_t)result;
}

static void *pty_min_blocking_reader(void *arg)
{
    char bytes[2];
    const int fd = (int)(intptr_t)arg;
    const int64_t result = read(fd, bytes, 2);
    if (result >= 0)
        memcpy(g_pty_io, bytes, (size_t)result);
    return (void *)(intptr_t)result;
}

static bool scenario_pty(void)
{
    const char *stage = "posix_openpt";
    int master = -1, slave = -1, peer = -1, tty = -1, blocking_slave = -1;
    pthread_t reader = 0;
    bool reader_active = false;
    bool ok = false;
    char path[32], buf[64];
    struct termios tio;

    master = posix_openpt(O_RDWR | O_NONBLOCK);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 || ptsname_r(master, path, sizeof(path)) != 0)
        goto out;
    stage = "open slave";
    slave = open(path, O_RDWR | O_NONBLOCK);
    if (slave < 0 || !isatty(master) || !isatty(slave))
        goto out;

    stage = "canonical input and echo";
    if (tcgetattr(slave, &tio) != 0 || !(tio.c_lflag & ICANON) || !(tio.c_lflag & ECHO))
        goto out;
    if (write(master, "a\n", 2) != 2 || read(slave, buf, 2) != 2 || memcmp(buf, "a\n", 2) != 0 ||
        read(master, buf, 3) != 3 || memcmp(buf, "a\r\n", 3) != 0)
        goto out;

    stage = "canonical EOF";
    const uint8_t eof = tio.c_cc[VEOF];
    if (write(master, &eof, 1) != 1 || read(slave, buf, 1) != 0)
        goto out;

    stage = "raw input";
    tio.c_lflag &= ~(ICANON | ECHO);
    if (tcsetattr(slave, TCSANOW, &tio) != 0 || write(master, "raw", 3) != 3 || read(slave, buf, 3) != 3 ||
        memcmp(buf, "raw", 3) != 0)
        goto out;
    stage = "nonblocking empty read";
    errno = 0;
    if (read(slave, buf, 1) != -1 || errno != EAGAIN)
        goto out;

    stage = "raw VMIN and VTIME";
    blocking_slave = open(path, O_RDWR);
    if (blocking_slave < 0)
        goto out;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 2;
    if (tcsetattr(blocking_slave, TCSANOW, &tio) != 0)
        goto out;
    struct timespec vtime_start, vtime_end;
    if (clock_gettime(CLOCK_MONOTONIC, &vtime_start) != 0 || read(blocking_slave, buf, 1) != 0 ||
        clock_gettime(CLOCK_MONOTONIC, &vtime_end) != 0)
        goto out;
    const uint64_t vtime_ns = ((uint64_t)vtime_end.tv_sec - (uint64_t)vtime_start.tv_sec) * 1000000000ULL +
                              (int64_t)vtime_end.tv_nsec - (int64_t)vtime_start.tv_nsec;
    if (vtime_ns < 150000000ULL || vtime_ns > 2000000000ULL)
        goto out;

    tio.c_cc[VMIN] = 2;
    if (tcsetattr(blocking_slave, TCSANOW, &tio) != 0 || !pty_write_exact(master, "a", 1) ||
        read(blocking_slave, buf, 2) != 1 || buf[0] != 'a')
        goto out;
    if (!pty_write_exact(master, "bc", 2) || read(blocking_slave, buf, 2) != 2 || memcmp(buf, "bc", 2) != 0)
        goto out;

    tio.c_cc[VTIME] = 0;
    if (tcsetattr(blocking_slave, TCSANOW, &tio) != 0 || !pty_write_exact(master, "d", 1) ||
        pthread_create(&reader, NULL, pty_min_blocking_reader, (void *)(intptr_t)blocking_slave) != 0)
        goto out;
    reader_active = true;
    sleep_ms(20);
    if (!pty_write_exact(master, "e", 1))
        goto out;
    void *min_result = NULL;
    if (pthread_join(reader, &min_result) != 0 || min_result != (void *)2 || memcmp(g_pty_io, "de", 2) != 0)
        goto out;
    reader_active = false;

    stage = "blocking read";
    tio.c_cc[VMIN] = 1;
    if (tcsetattr(blocking_slave, TCSANOW, &tio) != 0 ||
        pthread_create(&reader, NULL, pty_blocking_reader, (void *)(intptr_t)blocking_slave) != 0)
        goto out;
    reader_active = true;
    sleep_ms(20);
    if (write(master, "b", 1) != 1)
        goto out;
    void *read_result = NULL;
    if (pthread_join(reader, &read_result) != 0 || read_result != (void *)1 || g_pty_read_byte != 'b')
        goto out;
    reader_active = false;
    close(blocking_slave);
    blocking_slave = -1;

    stage = "output postprocessing";
    if (write(slave, "z\n", 2) != 2 || read(master, buf, 3) != 3 || memcmp(buf, "z\r\n", 3) != 0)
        goto out;

    stage = "poll";
    if (write(master, "q", 1) != 1)
        goto out;
    struct pollfd pfd = {slave, POLLIN, 0};
    if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLIN) || read(slave, buf, 1) != 1 || buf[0] != 'q')
        goto out;

    stage = "winsize and pgrp";
    struct winsize ws = {40, 100, 0, 0}, read_ws = {0};
    if (ioctl(slave, TIOCSWINSZ, &ws) != 0 || ioctl(slave, TIOCGWINSZ, &read_ws) != 0 || read_ws.ws_row != 40 ||
        read_ws.ws_col != 100)
        goto out;
    const pid_t sid = setsid();
    if (sid < 0 && (errno != EPERM || getsid(0) != getpid()))
        goto out;
    if (ioctl(slave, TIOCSCTTY, 0) != 0)
        goto out;
    const int pgid = getpgrp();
    if (ioctl(slave, TIOCSPGRP, &pgid) != 0)
        goto out;
    int read_pgid = 0, read_sid = 0;
    if (ioctl(slave, TIOCGPGRP, &read_pgid) != 0 || read_pgid != pgid || ioctl(slave, TIOCGSID, &read_sid) != 0 ||
        read_sid != getsid(0))
        goto out;

    stage = "background job control";
    if (!scenario_pty_job_control(master, slave))
        goto out;

    stage = "foreground SIGINT";
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = record_pty_sigint;
    g_pty_sigint_count = 0;
    if (sigaction(SIGINT, &sa, NULL) != 0)
        goto out;
    const uint8_t intr = tio.c_cc[VINTR];
    if (write(master, &intr, 1) != 1 || g_pty_sigint_count != 1)
        goto out;

    stage = "signal queue flushing";
    if (!pty_write_exact(slave, "old", 3) || !pty_write_exact(master, "old", 3) || !pty_write_exact(master, &intr, 1) ||
        g_pty_sigint_count != 2 || read(master, buf, 1) != -1 || errno != EAGAIN || read(slave, buf, 1) != -1 ||
        errno != EAGAIN)
        goto out;
    tio.c_lflag |= NOFLSH;
    if (tcsetattr(slave, TCSANOW, &tio) != 0 || !pty_write_exact(slave, "keep", 4) ||
        !pty_write_exact(master, "keep", 4) || !pty_write_exact(master, &intr, 1) || g_pty_sigint_count != 3 ||
        !pty_read_exact(master, buf, 4) || memcmp(buf, "keep", 4) != 0 || !pty_read_exact(slave, buf, 4) ||
        memcmp(buf, "keep", 4) != 0)
        goto out;
    tio.c_lflag &= ~NOFLSH;
    if (tcsetattr(slave, TCSANOW, &tio) != 0)
        goto out;

    stage = "canonical flush retry";
    tio.c_lflag &= ~(ICANON | ECHO);
    memset(g_pty_io, 'f', 16300);
    if (tcsetattr(slave, TCSANOW, &tio) != 0 || !pty_write_exact(master, g_pty_io, 16300))
        goto out;
    tio.c_lflag |= ICANON | ECHO;
    memset(g_pty_io, 'a', 100);
    if (tcsetattr(slave, TCSANOW, &tio) != 0 || !pty_write_exact(master, g_pty_io, 100))
        goto out;
    errno = 0;
    if (write(master, "\n", 1) != -1 || errno != EAGAIN || !pty_read_exact(slave, g_pty_io, 16300) ||
        g_pty_io[0] != 'f' || !pty_write_exact(master, "\n", 1) || !pty_read_exact(slave, g_pty_io, 101) ||
        g_pty_io[0] != 'a' || g_pty_io[99] != 'a' || g_pty_io[100] != '\n' || read(slave, buf, 1) != -1 ||
        errno != EAGAIN)
        goto out;

    stage = "full canonical line delimiter";
    memset(g_pty_io, 'b', 4096);
    if (!pty_write_exact(master, g_pty_io, 4096) || !pty_write_exact(master, "\n", 1) ||
        !pty_read_exact(slave, g_pty_io, 4097) || g_pty_io[0] != 'b' || g_pty_io[4095] != 'b' || g_pty_io[4096] != '\n')
        goto out;

    stage = "master cannot acquire controlling tty";
    errno = 0;
    if (ioctl(master, TIOCSCTTY, 0) != -1 || errno != ENOTTY)
        goto out;

    stage = "controlling tty";
    tty = open("/dev/tty", O_RDWR | O_NONBLOCK);
    if (tty < 0 || !isatty(tty))
        goto out;
    close(tty);
    tty = -1;

    stage = "TIOCGPTPEER";
    peer = ioctl(master, TIOCGPTPEER, 0);
    if (peer < 0 || !isatty(peer))
        goto out;
    close(peer);
    peer = -1;

    stage = "master hangup";
    struct sigaction hup;
    memset(&hup, 0, sizeof(hup));
    hup.sa_handler = record_pty_sighup;
    g_pty_sighup_count = 0;
    if (sigaction(SIGHUP, &hup, NULL) != 0)
        goto out;
    close(master);
    master = -1;
    if (g_pty_sighup_count != 1)
        goto out;
    errno = 0;
    if (read(slave, buf, 1) != 0 || write(slave, "x", 1) != -1 || errno != EIO)
        goto out;
    close(slave);
    slave = -1;

    stage = "openpty and slot recycling";
    if (openpty(&master, &slave, path, NULL, NULL) != 0 || !isatty(master) || !isatty(slave))
        goto out;
    ok = true;

out:
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario pty: %s failed, errno %d", stage, errno);
    if (reader_active) {
        if (master >= 0) {
            close(master);
            master = -1;
        }
        (void)pthread_join(reader, NULL);
    }
    if (tty >= 0)
        close(tty);
    if (peer >= 0)
        close(peer);
    if (blocking_slave >= 0)
        close(blocking_slave);
    if (slave >= 0)
        close(slave);
    if (master >= 0)
        close(master);
    return ok;
}

/* ---- libc: memory search, numeric conversions and pthread attributes. -- */

static void *libc_worker(void *arg)
{
    return arg;
}

static bool scenario_config_atomic(void)
{
    static const char path[] = "/data/CFGATOMIC.TEST";
    static const char tmp[] = "/data/CFGATOMIC.TEST.tmp";
    static const char backup[] = "/data/CFGATOMIC.TEST.bak";
    char text[64];
    const char *stage = "initial replacement";
    int fd = -1;
    bool ok = false;
    unlink(path);
    unlink(tmp);
    unlink(backup);

    if (!cfg_write_text_file_atomic(path, "first\n")) {
        stage = "initial write";
        goto out;
    }
    stage = "initial read";
    if (!cfg_read_text_file(path, text, sizeof(text)) || strcmp(text, "first\n") != 0)
        goto out;

    // Simulate interruption after the old generation moved aside: the read
    // must recover the backup when the primary is absent.
    stage = "backup recovery";
    if (rename(path, backup) != 0 || !cfg_read_text_file(path, text, sizeof(text)) || strcmp(text, "first\n") != 0)
        goto out;
    stage = "second replacement";
    if (!cfg_write_text_file_atomic(path, "second\n") || !cfg_read_text_file(path, text, sizeof(text)) ||
        strcmp(text, "second\n") != 0)
        goto out;
    stage = "replacement cleanup";
    struct stat st;
    if (stat(tmp, &st) == 0 || stat(backup, &st) == 0)
        goto out;

    // An open original cannot be renamed. Replacement must fail without
    // changing its contents or claiming success.
    stage = "open original failure";
    fd = open(path, O_RDONLY);
    if (fd < 0 || cfg_write_text_file_atomic(path, "blocked\n"))
        goto out;
    if (!cfg_read_text_file(path, text, sizeof(text)) || strcmp(text, "second\n") != 0)
        goto out;
    close(fd);
    fd = -1;
    ok = true;

out:
    if (fd >= 0)
        close(fd);
    unlink(path);
    unlink(tmp);
    unlink(backup);
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario libc: atomic config replacement failed at %s, errno %d", stage, errno);
    return ok;
}

static int libc_int_compare(const void *left, const void *right)
{
    const int a = *(const int *)left;
    const int b = *(const int *)right;
    return (a > b) - (a < b);
}

static jmp_buf libc_jump_buffer;

__attribute__((noinline)) static void libc_jump_away(void)
{
    longjmp(libc_jump_buffer, 37);
}

static volatile int libc_signal_count;

static void libc_record_signal(int signal_number)
{
    if (signal_number == SIGUSR2)
        libc_signal_count++;
}

/* ---- accounts: lookup in /etc/passwd and /etc/group. ---------------------- */

// Writes `text` to a file in the RAM overlay, replacing what was there.
static bool accounts_write(const char *path, const char *text)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return false;
    const size_t length = strlen(text);
    const bool ok = write(fd, text, length) == (ssize_t)length;
    close(fd);
    return ok;
}

static bool scenario_accounts(void)
{
    bool ok = true;

    // The image ships one account: root, with a password marker that no
    // password can match.
    const struct passwd *root = getpwnam("root");
    if (!root || root->pw_uid != 0 || root->pw_gid != 0 || strcmp(root->pw_dir, "/Users/root") != 0 ||
        strcmp(root->pw_shell, "/bin/uosh") != 0 || strcmp(root->pw_passwd, "*") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: the root account is %s uid %u gid %u dir %s shell %s password %s",
                  root ? root->pw_name : "(none)", root ? root->pw_uid : 0u, root ? root->pw_gid : 0u,
                  root ? root->pw_dir : "", root ? root->pw_shell : "", root ? root->pw_passwd : "");
        ok = false;
    }
    root = getpwuid(0);
    if (!root || strcmp(root->pw_name, "root") != 0 || getpwnam("no-such-user") != NULL || getpwuid(4242) != NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: lookup by user id, or of a missing account, is wrong (errno %d)",
                  errno);
        ok = false;
    }

    // LOGNAME is not a login-session database here. getlogin reports the
    // passwd account for the effective uid, independently of that variable.
    const char *old_logname = getenv("LOGNAME");
    const bool had_logname = old_logname != NULL;
    char *saved_logname = had_logname ? strdup(old_logname) : NULL;
    const bool logname_saved = !had_logname || saved_logname != NULL;
    bool login_ok = logname_saved && setenv("LOGNAME", "not-the-account", 1) == 0;
    if (login_ok) {
        const char *login = getlogin();
        login_ok = login && strcmp(login, "root") == 0;
    }
    if (logname_saved) {
        const int restored = had_logname ? setenv("LOGNAME", saved_logname, 1) : unsetenv("LOGNAME");
        login_ok = restored == 0 && login_ok;
    } else {
        login_ok = false;
    }
    free(saved_logname);
    if (!login_ok) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: getlogin did not use the effective uid account model", 0);
        ok = false;
    }

    struct passwd pwd;
    struct passwd *found = NULL;
    char buffer[512];
    if (getpwnam_r("root", &pwd, buffer, sizeof(buffer), &found) != 0 || found != &pwd ||
        strcmp(pwd.pw_gecos, "System Administrator") != 0 || pwd.pw_name < buffer ||
        pwd.pw_name >= buffer + sizeof(buffer)) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: getpwnam_r failed, errno %d", errno);
        ok = false;
    }
    if (getpwnam_r("root", &pwd, buffer, 8, &found) != ERANGE || found != NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: a small buffer was not rejected (errno %d)", errno);
        ok = false;
    }
    if (getpwnam_r("no-such-user", &pwd, buffer, sizeof(buffer), &found) != 0 || found != NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: a missing account is not an empty result (errno %d)", errno);
        ok = false;
    }

    const struct group *group = getgrnam("root");
    if (!group || group->gr_gid != 0 || group->gr_mem[0] != NULL || !getgrgid(0) || getgrnam("no-such-group")) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: the root group is wrong (errno %d)", errno);
        ok = false;
    }

    // A richer file exercises member lists, comments, blank lines and a
    // record longer than the line buffer, which is skipped whole. The real
    // file is put back afterwards.
    static char pad[640];
    memset(pad, 'x', sizeof(pad) - 1);
    char richer[1024];
    snprintf(richer, sizeof(richer),
             "# a comment\n\nwheel:*:10:root,adm\r\nempty:*:20:\nlong:*:40:%s\nstaff:*:50:alice,bob,\n", pad);
    if (!accounts_write("/etc/group", richer)) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: could not replace /etc/group, errno %d", errno);
        return false;
    }

    struct group grp;
    struct group *group_found = NULL;
    if (getgrnam_r("wheel", &grp, buffer, sizeof(buffer), &group_found) != 0 || group_found != &grp ||
        grp.gr_gid != 10 || !grp.gr_mem[0] || strcmp(grp.gr_mem[0], "root") != 0 || strcmp(grp.gr_mem[1], "adm") != 0 ||
        grp.gr_mem[2] != NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: the wheel group's members are wrong (errno %d)", errno);
        ok = false;
    }
    group = getgrgid(20);
    if (!group || group->gr_gid != 20 || group->gr_mem[0] != NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: a group without members is wrong (errno %d)", errno);
        ok = false;
    }
    group = getgrnam("staff");
    if (!group || !group->gr_mem[0] || strcmp(group->gr_mem[0], "alice") != 0 || strcmp(group->gr_mem[1], "bob") != 0 ||
        group->gr_mem[2] != NULL) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: a trailing comma was not ignored (errno %d)", errno);
        ok = false;
    }
    if (getgrnam("long") || getgrgid(40) || getgrnam_r("wheel", &grp, buffer, 4, &group_found) != ERANGE) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: the long record or a small buffer was handled wrongly (errno %d)",
                  errno);
        ok = false;
    }
    int seen = 0;
    while ((group = getgrent()) != NULL)
        seen++;
    setgrent();
    group = getgrent();
    endgrent();
    if (seen != 3 || !group || strcmp(group->gr_name, "wheel") != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: sequential reading saw %d groups", seen);
        ok = false;
    }

    seen = 0;
    while ((root = getpwent()) != NULL) {
        if (strcmp(root->pw_name, "root") != 0)
            ok = false;
        seen++;
    }
    endpwent();
    if (seen != 1) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: sequential reading saw %d accounts", seen);
        ok = false;
    }

    if (!accounts_write("/etc/group", "root:*:0:\n")) {
        LOG_ERROR(LOG_SCOPE, "scenario accounts: could not restore /etc/group, errno %d", errno);
        ok = false;
    }
    return ok;
}

/* ---- file attributes: truncation, times, modes and owners through libc. ---- */

// Makes the same requests without privileges: each one must be refused, and
// with the error the permission model prescribes. Returns 0 when all five
// were, or 100 plus the number that were not.
static int file_attribute_child(const char *path)
{
    int refused = 0;
    if (setuid(5) != 0)
        return 99;
    if (chmod(path, 0644) == -1 && errno == EPERM)
        refused++;
    if (chown(path, 0, 0) == -1 && errno == EPERM)
        refused++;
    struct timespec times[2] = {{946684800, 0}, {946684800, 0}};
    if (utimensat(AT_FDCWD, path, times, 0) == -1 && errno == EPERM)
        refused++;
    // Setting both times to the current time only needs write permission,
    // which this user does not have on a file that belongs to root.
    if (utimensat(AT_FDCWD, path, NULL, 0) == -1 && errno == EACCES)
        refused++;
    if (truncate(path, 1) == -1 && errno == EACCES)
        refused++;
    return refused == 5 ? 0 : 100 + refused;
}

static bool file_attribute_check_symlinks(const char *target, const char *link, const char *dangling)
{
    unlink(target);
    unlink(link);
    unlink(dangling);
    bool ok = true;

    const struct timespec target_times[2] = {{946857600, 0}, {946857600, 0}};
    const struct timespec link_times[2] = {{946771200, 0}, {946771200, 0}};
    const struct timespec follow_times[2] = {{946944000, 0}, {946944000, 0}};
    int fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || close(fd) != 0 || utimensat(AT_FDCWD, target, target_times, 0) != 0 || symlink(target, link) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: could not create the symlink fixture for %s (errno %d)", link, errno);
        ok = false;
    }

    struct stat link_info;
    struct stat target_info;
    if (utimensat(AT_FDCWD, link, link_times, AT_SYMLINK_NOFOLLOW) != 0 || lstat(link, &link_info) != 0 ||
        stat(target, &target_info) != 0 || !S_ISLNK(link_info.st_mode) || link_info.st_mtime != 946771200 ||
        target_info.st_mtime != 946857600) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: no-follow timestamps did not update only %s (errno %d)", link, errno);
        ok = false;
    }
    if (utimensat(AT_FDCWD, link, follow_times, 0) != 0 || lstat(link, &link_info) != 0 ||
        stat(target, &target_info) != 0 || link_info.st_mtime != 946771200 || target_info.st_mtime != 946944000) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: following timestamps did not update only %s (errno %d)", target, errno);
        ok = false;
    }

    errno = 0;
    if (symlink("/no/such/attr-target", dangling) != 0 ||
        utimensat(AT_FDCWD, dangling, link_times, AT_SYMLINK_NOFOLLOW) != 0 || lstat(dangling, &link_info) != 0 ||
        !S_ISLNK(link_info.st_mode) || link_info.st_mtime != 946771200 ||
        utimensat(AT_FDCWD, dangling, follow_times, 0) != -1 || errno != ENOENT) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: dangling symlink timestamps failed for %s (errno %d)", dangling, errno);
        ok = false;
    }

    unlink(dangling);
    unlink(link);
    unlink(target);
    return ok;
}

static bool scenario_file_attributes(void)
{
    const int64_t root_type = filesystem_type("/");
    if (root_type != STATFS_UNIFS_MAGIC && root_type != STATFS_FAT_MAGIC) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: could not identify the root filesystem", 0);
        return false;
    }
    const bool root_is_unifs = root_type == STATFS_UNIFS_MAGIC;

    static char ram_path[] = "/attr-ram-test";
    static char fat_path[] = "/data/attr-test.bin";
    bool ok = true;
    unlink(ram_path);

    int fd = open(ram_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    struct stat info;
    // Truncation through the descriptor and through the path.
    if (fd < 0 || write(fd, "abc", 3) != 3 || ftruncate(fd, 2) != 0 || fstat(fd, &info) != 0 || info.st_size != 2) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: could not truncate %s by descriptor (errno %d)", ram_path, errno);
        ok = false;
    }
    if (fd >= 0)
        close(fd);
    if (truncate(ram_path, 5) != 0 || stat(ram_path, &info) != 0 || info.st_size != 5) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: could not truncate %s by path (errno %d)", ram_path, errno);
        ok = false;
    }

    struct timespec times[2] = {{946684800, 0}, {946771200, 0}};
    if (root_is_unifs) {
        // UNIFS stores whole-second access and modification times exactly.

        if (utimensat(AT_FDCWD, ram_path, times, 0) != 0 || stat(ram_path, &info) != 0 || info.st_atime != 946684800 ||
            info.st_mtime != 946771200) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: setting both times failed (errno %d)", errno);
            ok = false;
        }
        times[0].tv_nsec = UTIME_OMIT;
        times[1].tv_sec = 946857600;
        if (utimensat(AT_FDCWD, ram_path, times, 0) != 0 || stat(ram_path, &info) != 0 || info.st_atime != 946684800 ||
            info.st_mtime != 946857600) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: UTIME_OMIT did not leave the access time alone (errno %d)", errno);
            ok = false;
        }
        times[0].tv_nsec = 1000000000L;
        errno = 0;
        if (utimensat(AT_FDCWD, ram_path, times, 0) != -1 || errno != EINVAL) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: an out-of-range time was accepted (errno %d)", errno);
            ok = false;
        }

        // The current time, through a descriptor.
        times[0].tv_nsec = UTIME_NOW;
        times[1].tv_nsec = UTIME_NOW;
        fd = open(ram_path, O_RDONLY);
        if (fd < 0 || futimens(fd, times) != 0 || fstat(fd, &info) != 0 || info.st_atime != info.st_mtime ||
            info.st_mtime <= 946857600) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: futimens did not set the current time (errno %d)", errno);
            ok = false;
        }
        if (fd >= 0)
            close(fd);

        // The older whole-second and microsecond forms.
        struct utimbuf legacy = {123456789, 123456790};
        if (utime(ram_path, &legacy) != 0 || stat(ram_path, &info) != 0 || info.st_atime != 123456789 ||
            info.st_mtime != 123456790) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: utime failed (errno %d)", errno);
            ok = false;
        }
        struct timeval finer[2] = {{123456800, 500000}, {123456801, 0}};
        if (utimes(ram_path, finer) != 0 || stat(ram_path, &info) != 0 || info.st_mtime != 123456801) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: utimes failed (errno %d)", errno);
            ok = false;
        }
    }

    // UNIFS plain files have a fixed 0644 mode. Every file belongs to root
    // and to the root group on either filesystem.
    errno = 0;
    if (root_is_unifs && (chmod(ram_path, 0644) != 0 || chmod(ram_path, 0755) != -1 || errno != EPERM)) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: the mode of a plain file was changed (errno %d)", errno);
        ok = false;
    }
    fd = open(ram_path, O_RDONLY);
    if (fd < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: could not reopen the root test file (errno %d)", errno);
        ok = false;
    }
    errno = 0;
    if (root_is_unifs && (fd < 0 || fchmod(fd, 0600) != -1 || errno != EPERM)) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: fchmod changed the mode (errno %d)", errno);
        ok = false;
    }
    errno = 0;
    if (chown(ram_path, 0, 0) != 0 || chown(ram_path, 1, -1) != -1 || errno != EPERM || chown(ram_path, -1, 2) != -1 ||
        (fd >= 0 && fchown(fd, 0, 0) != 0) || lchown(ram_path, 0, 0) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: an owner other than root was accepted (errno %d)", errno);
        ok = false;
    }
    if (fd >= 0)
        close(fd);

    // UNIFS boot-image files are immutable. Bad arguments are refused on
    // either root filesystem before anything is touched.
    if (root_is_unifs) {
        errno = 0;
        if (utimensat(AT_FDCWD, "/etc/passwd", NULL, 0) != -1 || errno != EROFS || chmod("/etc/passwd", 0644) != -1 ||
            errno != EROFS) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: an immutable image file was changed (errno %d)", errno);
            ok = false;
        }
    }
    errno = 0;
    if (utimensat(AT_FDCWD, ram_path, NULL, 0x4000) != -1 || errno != EINVAL ||
        utimensat(5, "attr-ram-test", NULL, 0) != -1 || errno != ENOTSUP) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: a bad argument was accepted (errno %d)", errno);
        ok = false;
    }

    ok &= file_attribute_check_symlinks("/attr-target", "/attr-link", "/attr-dangling");

    // Without privilege none of it is allowed.
    const pid_t child = fork();
    if (child == 0)
        _exit(file_attribute_child(ram_path));
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario fattr: the unprivileged requests gave status %x", status);
        ok = false;
    }

    // The FAT32 data volume, when one is mounted: it stores times with
    // two-second resolution and keeps read-only as its one other mode.
    if (filesystem_type("/data") == STATFS_FAT_MAGIC) {
        unlink(fat_path);
        fd = open(fat_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        // Creation applies the open mode and umask, and stamps the time;
        // FAT's own modes are what later lookups report.
        if (fd < 0 || write(fd, "abc", 3) != 3 || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
            (info.st_mode & 07777) != 0644 || info.st_mtime < 946684800) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: a new file on the data volume is wrong (errno %d)", errno);
            ok = false;
        }
        if (fd >= 0)
            close(fd);
        times[0].tv_nsec = 0;
        times[1].tv_nsec = 0;
        times[0].tv_sec = 946684800;
        times[1].tv_sec = 946771200;
        if (utimensat(AT_FDCWD, fat_path, times, 0) != 0 || stat(fat_path, &info) != 0 || info.st_atime != 946684800 ||
            info.st_mtime != 946771200) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: times were not stored on the data volume (errno %d)", errno);
            ok = false;
        }
        times[1].tv_sec = 946771201;
        if (utimensat(AT_FDCWD, fat_path, times, 0) != 0 || stat(fat_path, &info) != 0 || info.st_mtime != 946771200) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: the data volume did not round to its resolution (errno %d)", errno);
            ok = false;
        }
        errno = 0;
        if (chmod(fat_path, 0555) != 0 || stat(fat_path, &info) != 0 || (info.st_mode & 07777) != 0555 ||
            chmod(fat_path, 0644) != -1 || errno != EPERM || chmod(fat_path, 0755) != 0 || stat(fat_path, &info) != 0 ||
            (info.st_mode & 07777) != 0755 || truncate(fat_path, 1) != 0 || stat(fat_path, &info) != 0 ||
            info.st_size != 1) {
            LOG_ERROR(LOG_SCOPE, "scenario fattr: the data volume's modes are wrong (errno %d)", errno);
            ok = false;
        }
        unlink(fat_path);
        ok &= file_attribute_check_symlinks("/data/attr-target", "/data/attr-link", "/data/attr-dangling");
    }

    unlink(ram_path);
    return ok;
}

static void *libc_alloc_stress(void *arg)
{
    const uintptr_t id = (uintptr_t)arg;
    for (uintptr_t i = 0; i < 500; i++) {
        const size_t size = 16 + ((i * 37 + id * 19) % 256);
        unsigned char *block = malloc(size);
        if (!block)
            return (void *)1;
        memset(block, (int)(i & 0xFF), size);
        unsigned char *grown = realloc(block, size + 64);
        if (!grown || grown[0] != (unsigned char)(i & 0xFF))
            return (void *)1;
        free(grown);
    }
    return NULL;
}

// Compile both assert forms in this one binary: the active checks pin success
// and abort, while the NDEBUG helper proves its expression is not evaluated.
#ifdef NDEBUG
#define THREADTEST_ASSERT_RESTORE_NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

static bool libc_assert_active_checks(void)
{
    int evaluations = 0;
    assert((++evaluations, true));
    return evaluations == 1;
}

static void libc_assert_failure(void)
{
    assert(false);
    abort();
}

#define NDEBUG
#include <assert.h>

static bool libc_assert_disabled_checks(void)
{
    int evaluations = 0;
    assert((++evaluations, false));
    return evaluations == 0;
}

#ifndef THREADTEST_ASSERT_RESTORE_NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#ifdef THREADTEST_ASSERT_RESTORE_NDEBUG
#undef THREADTEST_ASSERT_RESTORE_NDEBUG
#endif

static int libc_environment_child(void)
{
    static const char name[] = "UNIOS-libc-putenv";
    static const char prefix[] = "UNIOS-libc-putenv=";
    char borrowed[40] = "UNIOS-libc-putenv=one";
    char replacement[40] = "UNIOS-libc-putenv=replacement";

    if (putenv(borrowed) != 0 || getenv(name) != borrowed + sizeof(prefix) - 1)
        return 1;
    strcpy(borrowed, "UNIOS-libc-putenv=mutated");
    if (strcmp(getenv(name), "mutated") != 0)
        return 2;

    if (putenv(replacement) != 0 || getenv(name) != replacement + sizeof(prefix) - 1 ||
        strcmp(getenv(name), "replacement") != 0)
        return 3;
    if (setenv(name, "owned", 1) != 0 || strcmp(getenv(name), "owned") != 0)
        return 4;
    strcpy(replacement, "UNIOS-libc-putenv=changed");
    if (strcmp(getenv(name), "owned") != 0)
        return 5;

    if (putenv(borrowed) != 0 || strcmp(getenv(name), "mutated") != 0 || unsetenv(name) != 0 || getenv(name) != NULL)
        return 6;
    if (strcmp(borrowed, "UNIOS-libc-putenv=mutated") != 0)
        return 7;

    if (setenv("UNIOS-libc-owned", "owned", 1) != 0 || putenv(replacement) != 0)
        return 8;
    if (clearenv() != 0 || !environ || environ[0] != NULL || getenv(name) != NULL || getenv("UNIOS-libc-owned") != NULL)
        return 9;
    // Clearing a mixture of owned and borrowed entries must leave both stack
    // strings untouched and the allocator usable.
    if (strcmp(borrowed, "UNIOS-libc-putenv=mutated") != 0 || strcmp(replacement, "UNIOS-libc-putenv=changed") != 0)
        return 10;
    char *allocated = malloc(16);
    if (!allocated)
        return 11;
    free(allocated);

    if (putenv(borrowed) != 0 || strcmp(getenv(name), "mutated") != 0 || unsetenv(name) != 0 || clearenv() != 0)
        return 12;
    return 0;
}

static bool scenario_libc_assert_environment(void)
{
    if (!libc_assert_active_checks() || !libc_assert_disabled_checks()) {
        LOG_ERROR(LOG_SCOPE, "scenario libc: assert success or NDEBUG non-evaluation failed", 0);
        return false;
    }

    pid_t child = fork();
    if (child == 0) {
        libc_assert_failure();
        _exit(100);
    }
    if (child < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario libc: assert fork failed, errno %d", errno);
        return false;
    }
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) {
        LOG_ERROR(LOG_SCOPE, "scenario libc: failing assert child status was %x", status);
        return false;
    }

    child = fork();
    if (child == 0)
        _exit(libc_environment_child());
    if (child < 0) {
        LOG_ERROR(LOG_SCOPE, "scenario libc: environment fork failed, errno %d", errno);
        return false;
    }
    status = 0;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario libc: environment child failed check %d (status %x)",
                  WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
        return false;
    }
    return true;
}

static bool scenario_libc_select_bsearch(void)
{
    static const int sorted[] = {-8, -1, 0, 6, 19, 42};
    for (size_t i = 0; i < sizeof(sorted) / sizeof(sorted[0]); i++) {
        const int *found =
            bsearch(&sorted[i], sorted, sizeof(sorted) / sizeof(sorted[0]), sizeof(sorted[0]), libc_int_compare);
        if (!found || *found != sorted[i])
            return false;
    }
    static const int missing[] = {-9, 3, 43};
    for (size_t i = 0; i < sizeof(missing) / sizeof(missing[0]); i++) {
        if (bsearch(&missing[i], sorted, sizeof(sorted) / sizeof(sorted[0]), sizeof(sorted[0]), libc_int_compare) !=
            NULL)
            return false;
    }

    int descriptors[2];
    if (pipe(descriptors) != 0)
        return false;
    bool ok = false;
    fd_set readers;
    fd_set writers;
    struct timeval timeout = {0, 0};
    FD_ZERO(&readers);
    FD_ZERO(&writers);
    FD_SET(descriptors[0], &readers);
    FD_SET(descriptors[1], &writers);
    if (select(descriptors[1] + 1, &readers, &writers, NULL, &timeout) != 1 || FD_ISSET(descriptors[0], &readers) ||
        !FD_ISSET(descriptors[1], &writers))
        goto out;

    if (write(descriptors[1], "s", 1) != 1)
        goto out;
    FD_ZERO(&readers);
    FD_ZERO(&writers);
    FD_SET(descriptors[0], &readers);
    FD_SET(descriptors[1], &writers);
    timeout = (struct timeval){0, 0};
    if (select(descriptors[1] + 1, &readers, &writers, NULL, &timeout) != 2 || !FD_ISSET(descriptors[0], &readers) ||
        !FD_ISSET(descriptors[1], &writers))
        goto out;

    char byte = 0;
    if (read(descriptors[0], &byte, 1) != 1 || byte != 's')
        goto out;
    FD_ZERO(&readers);
    FD_SET(descriptors[0], &readers);
    timeout = (struct timeval){0, 1000};
    if (select(descriptors[0] + 1, &readers, NULL, NULL, &timeout) != 0 || FD_ISSET(descriptors[0], &readers))
        goto out;
    ok = true;

out:
    close(descriptors[0]);
    close(descriptors[1]);
    return ok;
}

static bool scenario_libc_portability(void)
{
    if (!scenario_libc_assert_environment())
        return false;

    char direct[256];
    if (!getcwd(direct, sizeof(direct)))
        return false;
    char *allocated = getcwd(NULL, 0);
    if (!allocated || strcmp(allocated, direct) != 0) {
        free(allocated);
        return false;
    }
    free(allocated);
    errno = 0;
    if (getcwd(NULL, 1) != NULL || errno != ERANGE)
        return false;

    if (!scenario_libc_select_bsearch()) {
        LOG_ERROR(LOG_SCOPE, "scenario libc: select or bsearch runtime checks failed", 0);
        return false;
    }

    if (sleep(0) != 0 || usleep(1000) != 0)
        return false;
    errno = 0;
    if (usleep(1000000) != -1 || errno != EINVAL)
        return false;
    struct timespec resolution;
    if (clock_getres(CLOCK_MONOTONIC, &resolution) != 0 || resolution.tv_sec != 0 || resolution.tv_nsec <= 0)
        return false;
    const struct timespec past = {0, 0};
    if (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &past, NULL) != 0)
        return false;

    if (sigemptyset(NULL) != -1 || sigfillset(NULL) != -1 || sigaddset(NULL, SIGINT) != -1 ||
        sigdelset(NULL, SIGINT) != -1 || sigismember(NULL, SIGINT) != -1 || errno != EINVAL ||
        killpg(getpgrp(), 0) != 0)
        return false;

    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_rwlock_t rwlock;
    if (pthread_mutex_init(&mutex, NULL) != 0 || pthread_cond_init(&cond, NULL) != 0 ||
        pthread_rwlock_init(&rwlock, NULL) != 0 || !pthread_equal(pthread_self(), pthread_self()) ||
        pthread_equal(pthread_self(), pthread_self() + 1) ||
        pthread_cond_timedwait(&cond, &mutex, &past) != ETIMEDOUT || pthread_mutex_destroy(&mutex) != 0 ||
        pthread_cond_destroy(&cond) != 0 || pthread_rwlock_destroy(&rwlock) != 0 ||
        pthread_mutex_lock(NULL) != EINVAL || pthread_mutex_unlock(NULL) != EINVAL ||
        pthread_mutex_trylock(NULL) != EINVAL || pthread_cond_wait(NULL, NULL) != EINVAL ||
        pthread_cond_signal(NULL) != EINVAL || pthread_cond_broadcast(NULL) != EINVAL ||
        pthread_rwlock_rdlock(NULL) != EINVAL || pthread_rwlock_wrlock(NULL) != EINVAL ||
        pthread_rwlock_unlock(NULL) != EINVAL)
        return false;

    struct in_addr address;
    const unsigned char expected_address[] = {192, 168, 1, 1};
    if (inet_pton(AF_INET, "192.168.1.1", &address) != 1 || memcmp(&address, expected_address, 4) != 0 ||
        inet_pton(AF_INET, "192.168.01.1", &address) != 0 || inet_pton(AF_INET, "192.168.00.1", &address) != 0 ||
        inet_pton(AF_INET, "192.168.0.1", &address) != 1)
        return false;

    if (filesystem_type("/") == STATFS_UNIFS_MAGIC) {
        if (!coreutil_write_fixture("/libc-absolute-time", "x"))
            return false;
        const struct timespec timestamps[2] = {{100, 0}, {100, 0}};
        struct stat timestamp_stat;
        const bool timestamps_ok = utimensat(999, "/libc-absolute-time", timestamps, 0) == 0 &&
                                   stat("/libc-absolute-time", &timestamp_stat) == 0 && timestamp_stat.st_mtime == 100;
        unlink("/libc-absolute-time");
        if (!timestamps_ok)
            return false;
    }

    errno = 0;
    if (setenv("UNIOS-invalid-env", NULL, 1) != -1 || errno != EINVAL)
        return false;
    errno = 0;
    if (malloc(SIZE_MAX) != NULL || errno != ENOMEM)
        return false;
    errno = 0;
    if (calloc(SIZE_MAX, 2) != NULL || errno != ENOMEM)
        return false;
    errno = 0;
    if (realloc(NULL, SIZE_MAX) != NULL || errno != ENOMEM)
        return false;

    pthread_t workers[4];
    for (uintptr_t i = 0; i < 4; i++) {
        if (pthread_create(&workers[i], NULL, libc_alloc_stress, (void *)i) != 0)
            return false;
    }
    for (size_t i = 0; i < 4; i++) {
        void *result = NULL;
        if (pthread_join(workers[i], &result) != 0 || result != NULL)
            return false;
    }

    const char bounded[] = {'a', 'b', 'c', 'd'};
    char output[32];
    int count = -1;
    signed char tiny_count = -1;
    long long wide_count = -1;
    if (strnlen(bounded, 2) != 2 || strnlen(bounded, 4) != 4 ||
        snprintf(output, sizeof(output), "%.2s", bounded) != 2 || strcmp(output, "ab") != 0 ||
        snprintf(output, sizeof(output), "ab%n%hhn%lln", &count, &tiny_count, &wide_count) != 2 ||
        strcmp(output, "ab") != 0 || count != 2 || tiny_count != 2 || wide_count != 2)
        return false;

    errno = 0;
    const double infinite_remainder = fmod(__builtin_inf(), 1.0);
    if (!__builtin_isnan(infinite_remainder) || errno != EDOM)
        return false;
    errno = 0;
    const double zero_remainder = fmod(1.0, 0.0);
    if (!__builtin_isnan(zero_remainder) || errno != EDOM || fmod(2.0, __builtin_inf()) != 2.0 ||
        !__builtin_isnan(fmod(__builtin_nan(""), 1.0)))
        return false;
    errno = 0;
    const double negative_root = sqrt(-1.0);
    if (!__builtin_isnan(negative_root) || errno != EDOM || !__builtin_signbit(sqrt(-0.0)) ||
        !__builtin_isinf(sqrt(__builtin_inf())) || !__builtin_isnan(sin(__builtin_nan(""))))
        return false;
    const double subnormal_root = sqrt(1e-310);
    const float subnormal_root_f = sqrtf(1e-40f);
    if (!(subnormal_root > 0.0) || fabs(subnormal_root * subnormal_root - 1e-310) > 1e-310 * 1e-5 ||
        !(subnormal_root_f > 0.0f) || fabsf(subnormal_root_f * subnormal_root_f - 1e-40f) > 1e-40f * 1e-4)
        return false;
    return true;
}

static bool scenario_libc(void)
{
    errno = 0;
    if (ret_int((int64_t)syscall0(0xFFFFu)) != -1 || errno != ENOSYS) {
        LOG_ERROR(LOG_SCOPE, "scenario libc: unknown syscall reported errno %d instead of ENOSYS", errno);
        return false;
    }
    if (!scenario_accounts())
        return false;
    if (!scenario_file_attributes())
        return false;
    if (!scenario_libc_portability())
        return false;

    static const unsigned char bytes[] = {0x00, 0x7f, 0x80, 0xff};
    if (memchr(bytes, 0x00, sizeof(bytes)) != bytes || memchr(bytes, 0x80, sizeof(bytes)) != bytes + 2 ||
        memchr(bytes, 0x180, sizeof(bytes)) != bytes + 2 || memchr(bytes, 0xff, sizeof(bytes) - 1) != NULL ||
        memchr(bytes, 0xff, sizeof(bytes)) != bytes + 3 || memchr(bytes, 0x55, sizeof(bytes)) != NULL ||
        memchr(bytes, 0x80, 0) != NULL)
        return false;

    if (!isalpha('A') || isalpha(-1) || !isblank('\t') || isblank('x') || tolower('Q') != 'q' || toupper('q') != 'Q')
        return false;

    int values[] = {9, -4, 18, 0, 7, 7, 2};
    qsort(values, sizeof(values) / sizeof(values[0]), sizeof(values[0]), libc_int_compare);
    static const int sorted[] = {-4, 0, 2, 7, 7, 9, 18};
    if (memcmp(values, sorted, sizeof(values)) != 0)
        return false;

    char *duplicate = strdup("duplicate");
    if (!duplicate || strcmp(duplicate, "duplicate") != 0)
        return false;
    free(duplicate);

    if (setenv("UNIOS-libc-env", "initial", 1) != 0 || setenv("UNIOS-libc-env", "ignored", 0) != 0 ||
        strcmp(getenv("UNIOS-libc-env"), "initial") != 0)
        return false;
    for (int i = 0; i < 512; i++) {
        char value[16];
        snprintf(value, sizeof(value), "%d", i);
        if (setenv("UNIOS-libc-env", value, 1) != 0 || strcmp(getenv("UNIOS-libc-env"), value) != 0)
            return false;
    }
    if (unsetenv("UNIOS-libc-env") != 0 || getenv("UNIOS-libc-env") != NULL)
        return false;

    if (strspn("aaab", "a") != 3 || strcspn("abc:def", ":") != 3 || strcmp(strpbrk("abcdef", "dz"), "def") != 0 ||
        strcasecmp("InterRUPT", "interrupt") != 0)
        return false;
    char padded[5] = {'x', 'x', 'x', 'x', 'x'};
    if (stpncpy(padded, "ab", 4) != padded + 2 || padded[0] != 'a' || padded[1] != 'b' || padded[2] != 0 ||
        padded[3] != 0 || padded[4] != 'x')
        return false;

    volatile int jump_state = 4;
    const int jumped = setjmp(libc_jump_buffer);
    if (jumped == 0) {
        jump_state = 9;
        libc_jump_away();
        return false;
    }
    if (jumped != 37 || jump_state != 9)
        return false;

    libc_signal_count = 0;
    const sighandler_t old_usr2 = signal(SIGUSR2, libc_record_signal);
    if (old_usr2 == SIG_ERR || raise(SIGUSR2) != 0 || libc_signal_count != 1 || signal(SIGUSR2, old_usr2) == SIG_ERR ||
        !strsignal(SIGINT) || strcasecmp(strsignal(SIGINT), "interrupt") != 0)
        return false;

    char *end = NULL;
    errno = 0;
    if (strtol("-9223372036854775808", &end, 10) != INT64_MIN || *end != '\0' || errno != 0)
        return false;
    if (strtol("9223372036854775808", &end, 10) != INT64_MAX || errno != ERANGE ||
        strtol("-9223372036854775809", &end, 10) != INT64_MIN || errno != ERANGE)
        return false;
    errno = 0;
    if (strtoul("18446744073709551615", &end, 10) != UINT64_MAX || errno != 0 ||
        strtoul("18446744073709551616", &end, 10) != UINT64_MAX || errno != ERANGE)
        return false;
    if (strtoull("z", &end, 36) != 35 || *end != '\0')
        return false;

    const char octal[] = "09";
    errno = 0;
    if (strtoul(octal, &end, 0) != 0 || end != octal + 1)
        return false;
    const char hex[] = "0x";
    if (strtoul(hex, &end, 0) != 0 || end != hex + 1)
        return false;
    const char invalid[] = "1";
    errno = 0;
    if (strtol(invalid, &end, 1) != 0 || end != invalid || errno != EINVAL)
        return false;
    if (atoi("2147483648") != 2147483647 || atoi("-2147483649") != (-2147483647 - 1))
        return false;

    errno = 0;
    const char decimal[] = " -12.5e2tail";
    if (strtod(decimal, &end) != -1250.0 || end != decimal + sizeof(" -12.5e2") - 1 || errno != 0 ||
        strtod("1.25", &end) != 1.25 || *end != '\0')
        return false;
    const char invalid_float[] = "not-a-number";
    if (strtod(invalid_float, &end) != 0.0 || end != invalid_float)
        return false;
    if (atof(decimal) != -1250.0 || atof(invalid_float) != 0.0 || atof("0.125") != 0.125)
        return false;
    errno = 0;
    if (strtod("1e10000", &end) != __builtin_inf() || errno != ERANGE)
        return false;
    errno = 0;
    if (strtod("1e-10000", &end) != 0.0 || errno != ERANGE)
        return false;

    char formatted[128];
    if (snprintf(formatted, sizeof(formatted), "%.4o", 18) != 4 || strcmp(formatted, "0022") != 0 ||
        snprintf(formatted, sizeof(formatted), "%+.2f", 1.25) != 5 || strcmp(formatted, "+1.25") != 0 ||
        snprintf(formatted, sizeof(formatted), "%.3g", 1234.0) != 8 || strcmp(formatted, "1.23e+03") != 0 ||
        snprintf(formatted, sizeof(formatted), "%#x", 42) != 4 || strcmp(formatted, "0x2a") != 0 ||
        snprintf(formatted, sizeof(formatted), "%*s", -6, "xy") != 6 || strcmp(formatted, "xy    ") != 0)
        return false;
    errno = 0;
    if (snprintf(formatted, sizeof(formatted), "%a", 1.0) != -1 || errno != ENOTSUP)
        return false;

    if (getuid() != geteuid() || getgid() != getegid() || getgroups(0, NULL) != 0 || sysconf(_SC_CLK_TCK) != CLK_TCK ||
        sysconf(_SC_OPEN_MAX) != OPEN_MAX || access("/bin/dash.elf", X_OK) != 0 ||
        faccessat(999, "/bin/dash.elf", X_OK, AT_EACCESS) != 0)
        return false;
    errno = 0;
    if (faccessat(AT_FDCWD, "/bin/dash.elf", X_OK, 0x4000) != -1 || errno != EINVAL ||
        faccessat(999, "relative", F_OK, 0) != -1 || errno != ENOTSUP || getgroups(-1, NULL) != -1 || errno != EINVAL)
        return false;

    const mode_t old_umask = umask(0027);
    const int mask_fd = open("/libc-umask-test", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    const mode_t observed_umask = umask(old_umask);
    struct stat mask_stat;
    const bool mask_mode_ok = filesystem_type("/") != STATFS_UNIFS_MAGIC ||
                              (fstat(mask_fd, &mask_stat) == 0 && (mask_stat.st_mode & 0777) == 0640);
    const bool mask_ok = observed_umask == 0027 && mask_fd >= 0 && mask_mode_ok;
    if (mask_fd >= 0)
        close(mask_fd);
    unlink("/libc-umask-test");
    if (!mask_ok)
        return false;

    if (!path_is_storage("/data") || !path_is_storage("/data/etc") || !path_is_storage("/Users") ||
        !path_is_storage("/Users/root/Downloads") || !path_is_storage("/Volumes") || !path_is_storage("/Volumes/USB") ||
        path_is_storage("/Users-other") || path_is_storage("/Volumeset") || path_is_storage("/tmp") ||
        path_is_storage(NULL))
        return false;

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0)
        return false;
    int detach = -1;
    size_t stack = 0;
    if (pthread_attr_getdetachstate(&attr, &detach) != 0 || detach != PTHREAD_CREATE_JOINABLE ||
        pthread_attr_getstacksize(&attr, &stack) != 0 || stack != PTHREAD_STACK_DEFAULT ||
        pthread_attr_setdetachstate(&attr, 99) != EINVAL || pthread_attr_setstacksize(&attr, 1) != EINVAL ||
        pthread_attr_setstacksize(&attr, 32768) != 0 || pthread_attr_getstacksize(&attr, &stack) != 0 || stack != 32768)
        return false;

    pthread_t worker;
    if (pthread_create(&worker, &attr, libc_worker, (void *)0x66) != 0)
        return false;
    void *result = NULL;
    if (pthread_join(worker, &result) != 0 || result != (void *)0x66)
        return false;

    if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0 ||
        pthread_attr_getdetachstate(&attr, &detach) != 0 || detach != PTHREAD_CREATE_DETACHED ||
        pthread_create(&worker, &attr, libc_worker, (void *)0x77) != 0)
        return false;
    if (pthread_join(worker, NULL) == 0 || !scenario_config_atomic())
        return false;
    return pthread_attr_destroy(&attr) == 0;
}

/* ---- stdio: buffered FILE streams over real descriptors. ---------------- */

static bool stdio_check_remove(void)
{
    static const char file[] = "/stdio-remove-file";
    static const char directory[] = "/stdio-remove-directory";
    static const char link[] = "/stdio-remove-link";
    bool ok = false;
    unlink(file);
    unlink(link);
    rmdir(directory);

    if (!coreutil_write_fixture(file, "remove-payload\n") || mkdir(directory, 0755) != 0 || symlink(file, link) != 0)
        goto out;
    if (remove(link) != 0 || !zlib_file_matches(file, "remove-payload\n", 15))
        goto out;
    errno = 0;
    if (lstat(link, &(struct stat){0}) == 0 || errno != ENOENT || remove(file) != 0)
        goto out;
    errno = 0;
    if (lstat(file, &(struct stat){0}) == 0 || errno != ENOENT || remove(directory) != 0)
        goto out;
    errno = 0;
    if (stat(directory, &(struct stat){0}) == 0 || errno != ENOENT)
        goto out;
    ok = true;

out:
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario stdio: remove file/directory/symlink failed, errno %d", errno);
    unlink(link);
    unlink(file);
    rmdir(directory);
    return ok;
}

static bool stdio_check_mkstemp(void)
{
    char first[] = "/stdio-mkstemp-XXXXXX";
    char second[] = "/stdio-mkstemp-XXXXXX";
    char invalid[] = "/stdio-mkstemp-XXXXX";
    int first_fd = -1;
    int second_fd = -1;
    bool ok = false;

    errno = 0;
    if (mkstemp(invalid) != -1 || errno != EINVAL || strcmp(invalid, "/stdio-mkstemp-XXXXX") != 0)
        goto out;
    errno = 0;
    if (mkstemp(NULL) != -1 || errno != EINVAL)
        goto out;

    first_fd = mkstemp(first);
    second_fd = mkstemp(second);
    if (first_fd < 0 || second_fd < 0 || first_fd == second_fd || strcmp(first, second) == 0 ||
        memcmp(first + strlen(first) - 6, "XXXXXX", 6) == 0 || memcmp(second + strlen(second) - 6, "XXXXXX", 6) == 0)
        goto out;
    if (write(first_fd, "first", 5) != 5 || write(second_fd, "second", 6) != 6 || lseek(first_fd, 0, SEEK_SET) != 0 ||
        lseek(second_fd, 0, SEEK_SET) != 0)
        goto out;
    char first_data[5];
    char second_data[6];
    if (read(first_fd, first_data, sizeof(first_data)) != (ssize_t)sizeof(first_data) ||
        read(second_fd, second_data, sizeof(second_data)) != (ssize_t)sizeof(second_data) ||
        memcmp(first_data, "first", sizeof(first_data)) != 0 || memcmp(second_data, "second", sizeof(second_data)) != 0)
        goto out;
    struct stat first_info;
    struct stat second_info;
    const int64_t type = filesystem_type(first);
    // Creation applies 0600 to either backend's live open vnode. After close,
    // UNIFS derives regular-file modes from content and FAT synthesizes its
    // own mode, so path lookups below check existence and type, not 0600.
    if ((type != STATFS_UNIFS_MAGIC && type != STATFS_FAT_MAGIC) || fstat(first_fd, &first_info) != 0 ||
        fstat(second_fd, &second_info) != 0 || (first_info.st_mode & 07777) != 0600 ||
        (second_info.st_mode & 07777) != 0600)
        goto out;
    if (close(first_fd) != 0)
        goto out;
    first_fd = -1;
    if (close(second_fd) != 0)
        goto out;
    second_fd = -1;

    if (stat(first, &first_info) != 0 || stat(second, &second_info) != 0 || !S_ISREG(first_info.st_mode) ||
        !S_ISREG(second_info.st_mode))
        goto out;
    ok = true;

out:
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario stdio: mkstemp validation/uniqueness/IO failed, errno %d", errno);
    if (first_fd >= 0)
        close(first_fd);
    if (second_fd >= 0)
        close(second_fd);
    unlink(first);
    unlink(second);
    return ok;
}

static bool stdio_check_tmpfile(void)
{
    static const char payload[] = "tmpfile-roundtrip";
    FILE *file = tmpfile();
    bool ok = false;
    if (!file)
        goto out;
    const int fd = fileno(file);
    const int descriptor_flags = fcntl(fd, F_GETFD);
    if (fd < 0 || descriptor_flags < 0 || (descriptor_flags & FD_CLOEXEC) == 0 ||
        fwrite(payload, 1, sizeof(payload) - 1, file) != sizeof(payload) - 1 || fflush(file) != 0 ||
        fseek(file, 0, SEEK_SET) != 0)
        goto out;
    char actual[sizeof(payload) - 1];
    if (fread(actual, 1, sizeof(actual), file) != sizeof(actual) || memcmp(actual, payload, sizeof(actual)) != 0 ||
        fgetc(file) != EOF)
        goto out;
    if (fclose(file) != 0) {
        file = NULL;
        goto out;
    }
    file = NULL;
    ok = true;

out:
    if (file)
        fclose(file);
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario stdio: tmpfile roundtrip or CLOEXEC failed, errno %d", errno);
    return ok;
}

static bool stdio_check_freopen(void)
{
    static const char old_path[] = "/stdio-freopen-old";
    static const char new_path[] = "/stdio-freopen-new";
    FILE *file = NULL;
    bool ok = false;
    unlink(old_path);
    unlink(new_path);

    file = fopen(old_path, "w+");
    if (!file || fwrite("old", 1, 3, file) != 3 || !coreutil_write_fixture(new_path, "stale-data"))
        goto out;
    // Reopening returns the same FILE object, flushes the old pending write,
    // and truncates the newly named file immediately.
    if (freopen(new_path, "w+", file) != file) {
        file = NULL;
        goto out;
    }
    struct stat info;
    if (!zlib_file_matches(old_path, "old", 3) || fstat(fileno(file), &info) != 0 || info.st_size != 0 ||
        fwrite("fresh", 1, 5, file) != 5)
        goto out;

    // The second reopen flushes "fresh". Append mode retains it and appends
    // even after the logical position is moved back to the beginning.
    if (freopen(new_path, "a+", file) != file) {
        file = NULL;
        goto out;
    }
    if (!zlib_file_matches(new_path, "fresh", 5) || fseek(file, 0, SEEK_SET) != 0 || fwrite("+", 1, 1, file) != 1 ||
        fflush(file) != 0 || !zlib_file_matches(new_path, "fresh+", 6))
        goto out;

    int old_fd = fileno(file);
    errno = 0;
    if (freopen("/no/such/stdio-parent/file", "r", file) != NULL || errno != ENOENT) {
        file = NULL;
        goto out;
    }
    file = NULL; // every freopen failure closes the old stream
    errno = 0;
    if (fcntl(old_fd, F_GETFD) != -1 || errno != EBADF)
        goto out;

    file = fopen(old_path, "r");
    if (!file)
        goto out;
    old_fd = fileno(file);
    errno = 0;
    if (freopen(NULL, "r", file) != NULL || errno != ENOTSUP) {
        file = NULL;
        goto out;
    }
    file = NULL;
    errno = 0;
    if (fcntl(old_fd, F_GETFD) != -1 || errno != EBADF)
        goto out;
    ok = true;

out:
    if (file)
        fclose(file);
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario stdio: freopen identity/flush/mode/error check failed, errno %d", errno);
    unlink(old_path);
    unlink(new_path);
    return ok;
}

static bool scenario_stdio(void)
{
    static const char path[] = "/data/STDIO.TEST";
    static const char expected[] = "hello\nworld\n tail";
    FILE *file = NULL;
    int raw_fd = -1;
    bool ok = false;
    unlink(path);

    char short_output[4];
    if (snprintf(short_output, sizeof(short_output), "abcdef") != 6 || strcmp(short_output, "abc") != 0)
        goto out;
    if (!stdio_check_remove() || !stdio_check_mkstemp() || !stdio_check_tmpfile() || !stdio_check_freopen())
        goto out;

    file = fopen(path, "w+");
    if (!file || fwrite("hello\nworld\n", 1, 12, file) != 12 || fflush(file) != 0 || ftell(file) != 12 ||
        fseek(file, 0, SEEK_SET) != 0)
        goto out;

    char line[16] = {0};
    if (!fgets(line, 4, file) || strcmp(line, "hel") != 0 || !fgets(line, 4, file) || strcmp(line, "lo\n") != 0 ||
        !fgets(line, sizeof(line), file) || strcmp(line, "world\n") != 0 || fgetc(file) != EOF || !feof(file))
        goto out;
    clearerr(file);
    if (fseek(file, 0, SEEK_SET) != 0 || fgetc(file) != 'h' || ungetc('X', file) != 'X' || ftell(file) != 0 ||
        fgetc(file) != 'X' || fgetc(file) != 'e')
        goto out;

    fpos_t position = 0;
    if (fgetpos(file, &position) != 0 || position != 2 || fseek(file, 0, SEEK_END) != 0 ||
        fprintf(file, " tail") != 5 || ftell(file) != 17 || fsetpos(file, &position) != 0 || fgetc(file) != 'l')
        goto out;
    char contents[32] = {0};
    if (fseek(file, 0, SEEK_SET) != 0 || fread(contents, 1, sizeof(expected) - 1, file) != sizeof(expected) - 1 ||
        memcmp(contents, expected, sizeof(expected) - 1) != 0)
        goto out;

    char big[9000];
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char)(i * 31u + 7u);
    if (fseek(file, 0, SEEK_END) != 0 || fwrite(big, 1, 8000, file) != 8000 || fflush(file) != 0 ||
        ftell(file) != 8017 || fseek(file, 17, SEEK_SET) != 0)
        goto out;
    char verify[8000];
    if (fread(verify, 1, sizeof(verify), file) != sizeof(verify) || memcmp(verify, big, sizeof(verify)) != 0)
        goto out;
    if (fclose(file) != 0)
        goto out;
    file = NULL;
    if (unlink(path) != 0)
        goto out;

    file = fopen(path, "w+");
    if (!file)
        goto out;
    char small_buffer[8];
    if (setvbuf(file, small_buffer, _IOFBF, sizeof(small_buffer)) != 0 || fwrite("buffered", 1, 8, file) != 8 ||
        fflush(file) != 0 || fseek(file, 0, SEEK_SET) != 0 || fread(contents, 1, 8, file) != 8 ||
        memcmp(contents, "buffered", 8) != 0)
        goto out;
    char long_text[2049];
    memset(long_text, 'q', sizeof(long_text) - 1);
    long_text[sizeof(long_text) - 1] = '\0';
    if (fseek(file, 0, SEEK_END) != 0 || fprintf(file, "%s", long_text) != 2048 || ftell(file) != 2056 ||
        fseek(file, 2055, SEEK_SET) != 0 || fgetc(file) != 'q')
        goto out;
    if (fclose(file) != 0)
        goto out;
    file = NULL;
    if (unlink(path) != 0)
        goto out;

    // Directory streams must accept real variable-length records and expose
    // newly created files/folders through both the root and canonical home.
    static const char directory[] = "/Users/root/STDIO.DIR";
    static const char created[] = "/Users/root/STDIO.DIR/FILE";
    unlink(created);
    rmdir(directory);
    if (mkdir(directory, 0755) != 0)
        goto out;
    raw_fd = open(created, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (raw_fd < 0)
        goto out;
    close(raw_fd);
    raw_fd = -1;
    DIR *root = opendir("/");
    if (!root || !readdir(root))
        goto out;
    closedir(root);
    DIR *home = opendir("/Users/root");
    bool found_directory = false;
    if (home) {
        struct dirent *entry;
        while ((entry = readdir(home)) != NULL) {
            if (strcmp(entry->d_name, "STDIO.DIR") == 0) {
                found_directory = true;
                break;
            }
        }
        closedir(home);
    }
    if (!found_directory || unlink(created) != 0 || rmdir(directory) != 0)
        goto out;

    raw_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (raw_fd < 0)
        goto out;
    file = fdopen(raw_fd, "r+");
    if (!file)
        goto out;
    raw_fd = -1; // fclose now owns it
    if (fileno(file) < 0) {
        // fdopen validates the descriptor; this branch only keeps the test's
        // ownership transition explicit without assuming a fixed fd number.
        goto out;
    }
    setbuf(file, NULL);
    if (fputc('Z', file) != 'Z' || fseek(file, 0, SEEK_SET) != 0 || fgetc(file) != 'Z' || fflush(NULL) != 0)
        goto out;
    if (fclose(file) != 0)
        goto out;
    file = NULL;
    if (unlink(path) != 0)
        goto out;

    errno = 0;
    if (fopen(path, "invalid") != NULL || errno != EINVAL)
        goto out;
    ok = true;

out:
    if (file)
        fclose(file);
    if (raw_fd >= 0)
        close(raw_fd);
    unlink(path);
    unlink("/Users/root/STDIO.DIR/FILE");
    rmdir("/Users/root/STDIO.DIR");
    return ok;
}

/* ---- file-backed VM: demand faults, COW, fork and cache coherence. ------ */

static uint8_t filevm_pattern(uint64_t offset)
{
    return (uint8_t)(offset * 37u + 11u);
}

static bool filevm_fill_file(const char *path, bool write_data)
{
    static const uint64_t fill_bytes = 768 * 1024;
    uint8_t chunk[65536];
    int fd = open(path, O_RDWR | (write_data ? O_CREAT | O_TRUNC : 0), 0644);
    if (fd < 0)
        return false;
    bool ok = true;
    for (uint64_t offset = 0; offset < fill_bytes; offset += sizeof(chunk)) {
        if (write_data) {
            for (size_t i = 0; i < sizeof(chunk); i++)
                chunk[i] = filevm_pattern(offset + i);
            if (write(fd, chunk, sizeof(chunk)) != (ssize_t)sizeof(chunk)) {
                ok = false;
                break;
            }
        } else {
            if (pread(fd, chunk, sizeof(chunk), offset) != (ssize_t)sizeof(chunk)) {
                ok = false;
                break;
            }
            for (size_t i = 0; i < sizeof(chunk); i++) {
                if (chunk[i] != filevm_pattern(offset + i)) {
                    ok = false;
                    break;
                }
            }
        }
        if (!ok)
            break;
    }
    close(fd);
    return ok;
}

static bool scenario_filevm_pressure(void)
{
    static const char fill_a[] = "/FILEVM.FILLA";
    static const char fill_b[] = "/FILEVM.FILLB";
    static const char disk_path[] = "/data/FILEVM.PRESS";
    static const char root_path[] = "/FILEVM.PRESS";
    const char *path = disk_path;
    int fd = -1;
    void *mapping = MAP_FAILED;
    bool ok = false;
    const char *stage = "cache fill A";

    unlink(fill_a);
    unlink(fill_b);
    unlink(disk_path);
    unlink(root_path);
    if (!filevm_fill_file(fill_a, true))
        goto out;
    stage = "cache fill B";
    if (!filevm_fill_file(fill_b, true))
        goto out;

    stage = "small mapped file";
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        path = root_path;
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    }
    if (fd < 0)
        goto out;
    uint8_t small[8192];
    for (size_t i = 0; i < sizeof(small); i++)
        small[i] = filevm_pattern(i);
    if (write(fd, small, sizeof(small)) != (ssize_t)sizeof(small))
        goto out;
    mapping = mmap(NULL, sizeof(small), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED)
        goto out;
    volatile uint8_t *bytes = (volatile uint8_t *)mapping;
    for (size_t i = 0; i < sizeof(small); i++) {
        if (bytes[i] != filevm_pattern(i))
            goto out;
    }

    stage = "eviction with mapped pages";
    if (!filevm_fill_file(fill_a, false))
        goto out;
    sync();
    for (size_t i = 0; i < sizeof(small); i++) {
        if (bytes[i] != filevm_pattern(i))
            goto out;
    }
    ok = true;

out:
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario filevm pressure: failed at %s, errno %d", stage, errno);
    if (mapping != MAP_FAILED)
        (void)munmap(mapping, sizeof(small));
    if (fd >= 0)
        close(fd);
    sync();
    unlink(fill_a);
    unlink(fill_b);
    unlink(disk_path);
    unlink(root_path);
    return ok;
}

static bool scenario_filevm(void)
{
    static const char disk_path[] = "/data/FILEVM.BIN";
    static const char root_path[] = "/FILEVM.BIN";
    static const char disk_renamed[] = "/data/FILEVM2.BIN";
    static const char root_renamed[] = "/FILEVM2.BIN";
    const char *path = disk_path;
    const char *renamed = disk_renamed;
    int fd = -1;
    void *shared = MAP_FAILED;
    void *private_map = MAP_FAILED;
    void *alias = MAP_FAILED;
    void *grown_map = MAP_FAILED;
    pid_t child = -1;
    bool child_reaped = false;
    bool ok = false;
    const char *stage = "open";

    unlink(disk_path);
    unlink(root_path);
    unlink(disk_renamed);
    unlink(root_renamed);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        path = root_path;
        renamed = root_renamed;
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    }
    if (fd < 0)
        goto out;

    stage = "write";
    uint8_t image[8192];
    for (size_t i = 0; i < sizeof(image); i++)
        image[i] = (uint8_t)(i * 29u + 3u);
    if (write(fd, image, sizeof(image)) != (ssize_t)sizeof(image))
        goto out;

    // Offset mappings start at the file's second page. Both VMAs and the
    // descriptor close precede the first fault, including in the child.
    stage = "map";
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096);
    private_map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 4096);
    if (shared == MAP_FAILED || private_map == MAP_FAILED)
        goto out;
    close(fd);
    fd = -1;

    // Neither mapping has a PTE. Once close and sync have retired clean cache
    // state, the VMA registration alone must still exclude storage mutation.
    stage = "mapped storage lifetime";
    sync();
    errno = 0;
    if (unlink(path) == 0 || errno != EBUSY)
        goto out;
    errno = 0;
    if (rename(path, renamed) == 0 || errno != EBUSY)
        goto out;

    stage = "fork";
    child = fork();
    if (child == 0) {
        volatile uint8_t *s = (volatile uint8_t *)shared;
        volatile uint8_t *p = (volatile uint8_t *)private_map;
        if (s[0] != image[4096])
            _exit(10);
        if (p[0] != image[4096])
            _exit(11);
        s[0] = 0xA7;
        p[0] = 0xB8;
        if (s[0] != 0xA7 || p[0] != 0xB8)
            _exit(12);
        if (munmap(shared, 4096) != 0 || munmap(private_map, 4096) != 0)
            _exit(13);
        _exit(0);
    }
    if (child < 0)
        goto out;

    stage = "wait";
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        LOG_ERROR(LOG_SCOPE, "scenario filevm: child status %x", status);
        goto out;
    }
    child_reaped = true;
    stage = "parent mappings";

    // The parent's private page has never been populated, so its first read
    // sees the current cache contents just like the shared mapping. Its first
    // write must then break COW without changing that shared cache page.
    volatile uint8_t *s = (volatile uint8_t *)shared;
    volatile uint8_t *p = (volatile uint8_t *)private_map;
    const uint8_t parent_shared = s[0];
    const uint8_t parent_private = p[0];
    if (parent_shared != 0xA7 || parent_private != 0xA7)
        goto out;
    p[0] = 0xC9;
    if (s[0] != 0xA7 || p[0] != 0xC9)
        goto out;

    stage = "pread";
    fd = open(path, O_RDWR);
    if (fd < 0)
        goto out;
    uint8_t readback = 0;
    if (pread(fd, &readback, 1, 4096) != 1 || readback != 0xA7)
        goto out;

    stage = "alias";
    alias = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096);
    if (alias == MAP_FAILED)
        goto out;
    volatile uint8_t *a = (volatile uint8_t *)alias;
    if (a[0] != 0xA7)
        goto out;
    a[0] = 0xD6;
    if (s[0] != 0xD6 || pread(fd, &readback, 1, 4096) != 1 || readback != 0xD6)
        goto out;

    stage = "growth";
    const uint8_t grown_byte = 0xE9;
    if (pwrite(fd, &grown_byte, 1, 8192) != 1)
        goto out;
    struct stat grown_stat;
    if (stat(path, &grown_stat) != 0 || grown_stat.st_size != 8193)
        goto out;
    grown_map = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 8192);
    if (grown_map == MAP_FAILED || *(volatile uint8_t *)grown_map != grown_byte)
        goto out;

    errno = 0;
    if (ftruncate(fd, 0) == 0 || errno != EBUSY)
        goto out;
    sync();
    ok = true;

out:
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario filevm: failed at %s, errno %d, child %d", stage, errno, child);
    if (grown_map != MAP_FAILED)
        (void)munmap(grown_map, 4096);
    if (alias != MAP_FAILED)
        (void)munmap(alias, 4096);
    if (private_map != MAP_FAILED)
        (void)munmap(private_map, 4096);
    if (shared != MAP_FAILED)
        (void)munmap(shared, 4096);
    if (fd >= 0)
        close(fd);
    if (child > 0 && !child_reaped) {
        (void)kill(child, SIGKILL);
        (void)waitpid(child, NULL, 0);
    }

    sync();
    unlink(disk_path);
    unlink(root_path);
    unlink(disk_renamed);
    unlink(root_renamed);
    if (ok)
        ok = scenario_filevm_pressure();
    return ok;
}

/* ---- Unix sockets: abstract names, datagrams, streams and SCM_RIGHTS. --- */

static socklen_t unix_abstract_address(struct sockaddr_un *address, const char *name)
{
    memset(address, 0, sizeof(*address));
    address->sun_family = AF_UNIX;
    const size_t len = strlen(name);
    memcpy(address->sun_path + 1, name, len);
    return (socklen_t)(sizeof(address->sun_family) + len + 1);
}

static socklen_t unix_path_address(struct sockaddr_un *address, const char *path)
{
    memset(address, 0, sizeof(*address));
    address->sun_family = AF_UNIX;
    const size_t len = strlen(path);
    memcpy(address->sun_path, path, len + 1);
    return (socklen_t)(sizeof(address->sun_family) + len + 1);
}

static bool unix_directory_has_socket(const char *name, ino_t ino)
{
    int fd = open("/tmp", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool found = false;
    char buffer[4096];
    while (!found) {
        ssize_t bytes = getdents64(fd, buffer, sizeof(buffer));
        if (bytes <= 0)
            break;
        size_t offset = 0;
        while (offset + offsetof(struct dirent, d_name) < (size_t)bytes) {
            struct dirent *entry = (struct dirent *)(buffer + offset);
            if (entry->d_reclen < offsetof(struct dirent, d_name) + 1 || offset + entry->d_reclen > (size_t)bytes)
                break;
            if (entry->d_type == DT_SOCK && entry->d_ino == ino && strcmp(entry->d_name, name) == 0) {
                found = true;
                break;
            }
            offset += entry->d_reclen;
        }
    }
    close(fd);
    return found;
}

static bool scenario_unix_pathname(void);

static bool scenario_unix(void)
{
    int server = -1, client = -1, accepted = -1, memfd = -1, received = -1;
    bool ok = false;
    struct sockaddr_un address;
    socklen_t address_len = unix_abstract_address(&address, "threadtest-dgram");
    server = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    client = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (server < 0 || client < 0 || bind(server, (struct sockaddr *)&address, address_len) != 0 ||
        connect(client, (struct sockaddr *)&address, address_len) != 0)
        goto out;

    memfd = memfd_create("unix-rights", 0);
    if (memfd < 0 || write(memfd, "rights", 6) != 6 || lseek(memfd, 0, SEEK_SET) != 0)
        goto out;
    struct iovec send_parts[] = {{"ab", 2}, {"cd", 2}};
    uint64_t send_control[(CMSG_SPACE(sizeof(int)) + sizeof(uint64_t) - 1) / sizeof(uint64_t)];
    memset(send_control, 0, sizeof(send_control));
    struct cmsghdr *cmsg = (struct cmsghdr *)send_control;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(cmsg), &memfd, sizeof(memfd));
    struct msghdr message = {0};
    message.msg_name = &address;
    message.msg_namelen = address_len;
    message.msg_iov = send_parts;
    message.msg_iovlen = 2;
    message.msg_control = send_control;
    message.msg_controllen = sizeof(send_control);
    if (sendmsg(client, &message, 0) != 4)
        goto out;

    char payload[4] = {0};
    struct iovec receive_parts[] = {{payload, 1}, {payload + 1, 3}};
    uint64_t receive_control[(CMSG_SPACE(sizeof(int)) + sizeof(uint64_t) - 1) / sizeof(uint64_t)];
    memset(receive_control, 0, sizeof(receive_control));
    memset(&message, 0, sizeof(message));
    message.msg_name = &address;
    message.msg_namelen = sizeof(address);
    message.msg_iov = receive_parts;
    message.msg_iovlen = 2;
    message.msg_control = receive_control;
    message.msg_controllen = sizeof(receive_control);
    if (recvmsg(server, &message, MSG_CMSG_CLOEXEC) != 4 || memcmp(payload, "abcd", 4) != 0 || message.msg_flags != 0 ||
        message.msg_namelen <= sizeof(address.sun_family))
        goto out;
    cmsg = CMSG_FIRSTHDR(&message);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
        cmsg->cmsg_len != CMSG_LEN(sizeof(int)))
        goto out;
    memcpy(&received, CMSG_DATA(cmsg), sizeof(received));
    char rights_data[6] = {0};
    if (received < 0 || (fcntl(received, F_GETFD) & FD_CLOEXEC) == 0 || read(received, rights_data, 6) != 6 ||
        memcmp(rights_data, "rights", 6) != 0 || lseek(memfd, 0, SEEK_CUR) != 6)
        goto out;
    close(received);
    received = -1;
    close(memfd);
    memfd = -1;

    if (send(client, "xyz", 3, 0) != 3)
        goto out;
    memset(&message, 0, sizeof(message));
    struct iovec short_part = {payload, 2};
    message.msg_iov = &short_part;
    message.msg_iovlen = 1;
    if (recvmsg(server, &message, MSG_TRUNC) != 3 || message.msg_flags != MSG_TRUNC)
        goto out;
    if (send(client, "pq", 2, 0) != 2)
        goto out;
    memset(&message, 0, sizeof(message));
    message.msg_iov = &short_part;
    message.msg_iovlen = 1;
    if (recvmsg(server, &message, MSG_PEEK) != 2 || memcmp(payload, "pq", 2) != 0 || recv(server, payload, 2, 0) != 2)
        goto out;
    close(client);
    client = -1;
    close(server);
    server = -1;

    address_len = unix_abstract_address(&address, "threadtest-stream");
    server = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    client = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (server < 0 || client < 0 || bind(server, (struct sockaddr *)&address, address_len) != 0 ||
        listen(server, 1) != 0 || accept(server, NULL, NULL) >= 0 || errno != EAGAIN ||
        connect(client, (struct sockaddr *)&address, address_len) != 0 || send(client, "hello", 5, 0) != 5)
        goto out;
    accepted = accept(server, NULL, NULL);
    if (accepted < 0 || recv(accepted, payload, sizeof(payload), 0) != 4)
        goto out;
    if (recv(accepted, payload, 1, 0) != 1 || payload[0] != 'o' || send(accepted, "ok", 2, 0) != 2 ||
        recv(client, payload, 2, 0) != 2 || memcmp(payload, "ok", 2) != 0)
        goto out;
    if (shutdown(client, SHUT_WR) != 0 || recv(accepted, payload, 1, 0) != 0)
        goto out;
    int domain = 0;
    socklen_t option_len = sizeof(domain);
    if (getsockopt(client, SOL_SOCKET, SO_DOMAIN, &domain, &option_len) != 0 || domain != AF_UNIX)
        goto out;
    close(accepted);
    accepted = -1;
    close(client);
    client = -1;
    close(server);
    server = -1;
    ok = scenario_unix_pathname();

out:
    if (received >= 0)
        close(received);
    if (memfd >= 0)
        close(memfd);
    if (accepted >= 0)
        close(accepted);
    if (client >= 0)
        close(client);
    if (server >= 0)
        close(server);
    return ok;
}

static bool scenario_unix_pathname(void)
{
    static const char stream_path[] = "/tmp/threadtest-unix-stream.sock";
    static const char dgram_path[] = "/tmp/threadtest-unix-dgram.sock";
    int server = -1, client = -1, probe = -1, accepted = -1, rebind = -1;
    int dgram_server = -1, dgram_client = -1, sender = -1, stale = -1;
    bool restore_cwd = false;
    bool ok = false;
    char saved_cwd[256];
    struct sockaddr_un address;
    struct stat named_stat;
    struct stat descriptor_stat;
    char data[8] = {0};
    unlink(stream_path);
    unlink(dgram_path);

    server = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    client = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    probe = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    socklen_t address_len = unix_path_address(&address, stream_path);
    if (server < 0 || client < 0 || probe < 0 || bind(server, (struct sockaddr *)&address, address_len) != 0)
        goto out;
    errno = 0;
    if (bind(client, (struct sockaddr *)&address, address_len) != -1 || errno != EADDRINUSE)
        goto out;
    if (stat(stream_path, &named_stat) != 0 || !S_ISSOCK(named_stat.st_mode) || fstat(server, &descriptor_stat) != 0 ||
        named_stat.st_ino == descriptor_stat.st_ino ||
        !unix_directory_has_socket("threadtest-unix-stream.sock", named_stat.st_ino))
        goto out;
    errno = 0;
    int named_fd = open(stream_path, O_RDONLY | O_CLOEXEC);
    if (named_fd >= 0) {
        close(named_fd);
        goto out;
    }
    if (errno != ENXIO || listen(server, 2) != 0)
        goto out;

    /* Resolve the client name relative to the process cwd, not the root. */
    if (!getcwd(saved_cwd, sizeof(saved_cwd)) || chdir("/tmp") != 0)
        goto out;
    restore_cwd = true;
    struct sockaddr_un relative;
    socklen_t relative_len = unix_path_address(&relative, "threadtest-unix-stream.sock");
    int connect_rc = connect(client, (struct sockaddr *)&relative, relative_len);
    if (chdir(saved_cwd) != 0)
        goto out;
    restore_cwd = false;
    if (connect_rc != 0 || send(client, "abc", 3, 0) != 3)
        goto out;
    accepted = accept4(server, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    const int accepted_status = accepted >= 0 ? fcntl(accepted, F_GETFL) : -1;
    const int accepted_descriptor = accepted >= 0 ? fcntl(accepted, F_GETFD) : 0;
    if (accepted < 0 || accepted_status < 0 || (accepted_status & O_ACCMODE) != O_RDWR ||
        (accepted_status & O_NONBLOCK) == 0 || (accepted_descriptor & FD_CLOEXEC) == 0 || unlink(stream_path) != 0 ||
        recv(accepted, data, 3, 0) != 3 || memcmp(data, "abc", 3) != 0)
        goto out;
    errno = 0;
    if (connect(probe, (struct sockaddr *)&address, address_len) != -1 || errno != ENOENT)
        goto out;

    /* The old listener remains open while a new socket takes the freed name. */
    rebind = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (rebind < 0 || bind(rebind, (struct sockaddr *)&address, address_len) != 0)
        goto out;
    close(server);
    server = -1;
    if (send(accepted, "z", 1, 0) != 1 || recv(client, data, 1, 0) != 1 || data[0] != 'z')
        goto out;

    FILE *socket_file = fdopen(client, "r+");
    if (!socket_file)
        goto out;
    client = -1;
    const bool socket_io_ok = send(accepted, "q", 1, 0) == 1 && fgetc(socket_file) == 'q' &&
                              fputc('r', socket_file) == 'r' && fflush(socket_file) == 0 &&
                              recv(accepted, data, 1, 0) == 1 && data[0] == 'r';
    const int socket_close = fclose(socket_file);
    if (!socket_io_ok || socket_close != 0)
        goto out;
    close(accepted);
    accepted = -1;

    /* Closing the new bound socket leaves a stale pathname until unlink. */
    close(rebind);
    rebind = -1;
    errno = 0;
    if (stat(stream_path, &named_stat) != 0 || !S_ISSOCK(named_stat.st_mode) ||
        connect(probe, (struct sockaddr *)&address, address_len) != -1 || errno != ECONNREFUSED)
        goto out;
    errno = 0;
    if (bind(probe, (struct sockaddr *)&address, address_len) != -1 || errno != EADDRINUSE ||
        unlink(stream_path) != 0 || bind(probe, (struct sockaddr *)&address, address_len) != 0)
        goto out;
    close(probe);
    probe = -1;
    if (unlink(stream_path) != 0)
        goto out;

    /* Datagrams use the same named vnodes for both connect and sendto. */
    dgram_server = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    dgram_client = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    sender = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    address_len = unix_path_address(&address, dgram_path);
    if (dgram_server < 0 || dgram_client < 0 || sender < 0 ||
        bind(dgram_server, (struct sockaddr *)&address, address_len) != 0 ||
        connect(dgram_client, (struct sockaddr *)&address, address_len) != 0 || send(dgram_client, "one", 3, 0) != 3 ||
        sendto(sender, "x", 1, 0, (struct sockaddr *)&address, address_len) != 1 ||
        recv(dgram_server, data, sizeof(data), 0) != 3 || memcmp(data, "one", 3) != 0 ||
        recv(dgram_server, data, sizeof(data), 0) != 1 || data[0] != 'x')
        goto out;
    if (unlink(dgram_path) != 0 || send(dgram_client, "ok", 2, 0) != 2 ||
        recv(dgram_server, data, sizeof(data), 0) != 2 || memcmp(data, "ok", 2) != 0)
        goto out;
    errno = 0;
    if (sendto(sender, "m", 1, 0, (struct sockaddr *)&address, address_len) != -1 || errno != ENOENT)
        goto out;

    stale = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (stale < 0 || bind(stale, (struct sockaddr *)&address, address_len) != 0)
        goto out;
    close(stale);
    stale = -1;
    errno = 0;
    if (sendto(sender, "s", 1, 0, (struct sockaddr *)&address, address_len) != -1 || errno != ECONNREFUSED ||
        unlink(dgram_path) != 0)
        goto out;
    rebind = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (rebind < 0 || bind(rebind, (struct sockaddr *)&address, address_len) != 0)
        goto out;
    close(rebind);
    rebind = -1;
    if (unlink(dgram_path) != 0)
        goto out;
    ok = true;

out:
    if (restore_cwd)
        chdir(saved_cwd);
    if (stale >= 0)
        close(stale);
    if (sender >= 0)
        close(sender);
    if (dgram_client >= 0)
        close(dgram_client);
    if (dgram_server >= 0)
        close(dgram_server);
    if (rebind >= 0)
        close(rebind);
    if (accepted >= 0)
        close(accepted);
    if (probe >= 0)
        close(probe);
    if (client >= 0)
        close(client);
    if (server >= 0)
        close(server);
    unlink(stream_path);
    unlink(dgram_path);
    if (!ok)
        LOG_ERROR(LOG_SCOPE, "scenario unix: pathname checks failed, errno %d", errno);
    return ok;
}

/* ---- terminal: a real shell on its controlling PTY. -------------------- */

static bool scenario_uosh_headless(void)
{
    bool ok = coreutil_check("uosh version", CU_ARGS("/bin/uosh", "--version"), 0, "uosh (uniOS) 1.0\n", "", NULL);
    ok &= coreutil_check("uosh noop", CU_ARGS("/bin/uosh", "-c", ":"), 0, "", "", NULL);
    ok &= coreutil_check("uosh positional", CU_ARGS("/bin/uosh", "-c", "echo \"$0:$1:$#\"; exit 7", "demo", "a b"), 7,
                         "demo:a b:1\n", "", NULL);
    ok &= coreutil_check("uosh native commands and lists",
                         CU_ARGS("/bin/uosh", "-c",
                                 "set NAME=world; echo \"hello $NAME\"; echo \"$NAME\" | cat; "
                                 "test \"$NAME\" = world && echo and-ok; false || echo or-ok"),
                         0, "hello world\nworld\nand-ok\nor-ok\n", "", NULL);
    ok &= coreutil_check("uosh assignments",
                         CU_ARGS("/bin/uosh", "-c",
                                 "FOO=old; FOO=bar cd /tmp; echo cd-$FOO; FOO=bar /bin/uosh -c 'echo external-$FOO'; "
                                 "echo parent-$FOO; FOO=bar export FOO; echo special-$FOO; cd /"),
                         0, "cd-old\nexternal-bar\nparent-old\nspecial-bar\n", "", NULL);
    ok &= coreutil_check("uosh field expansion",
                         CU_ARGS("/bin/uosh", "-c",
                                 "EMPTY=; LIST='one two'; echo x $EMPTY y; echo x \"$EMPTY\" y; "
                                 "for item in $LIST; do echo field-$item; done"),
                         0, "x y\nx  y\nfield-one\nfield-two\n", "", NULL);
    ok &= coreutil_check("uosh positional fields",
                         CU_ARGS("/bin/uosh", "-c",
                                 "for item in \"$@\"; do echo at-$item; done; "
                                 "for item in \"pre$@post\"; do echo wrapped-$item; done; "
                                 "for item in \"$*\"; do echo star-$item; done",
                                 "demo", "a b", "c"),
                         0, "at-a b\nat-c\nwrapped-prea b\nwrapped-cpost\nstar-a b c\n", "", NULL);
    ok &= coreutil_check("uosh combined -ic", CU_ARGS("/bin/uosh", "-ic", "echo combined-ok; exit 0"), 0,
                         "combined-ok\n", "", NULL);
    ok &= coreutil_check("uosh combined -ci", CU_ARGS("/bin/uosh", "-ci", "echo combined-ci; exit 0"), 0,
                         "combined-ci\n", "", NULL);
    ok &= coreutil_check("uosh exec utility", CU_ARGS("/bin/uosh", "-c", "exec /bin/echo exec-ok; echo exec-bad"), 0,
                         "exec-ok\n", "", NULL);
    unlink("/cu-uosh-exec");
    ok &=
        coreutil_check("uosh exec redirection", CU_ARGS("/bin/uosh", "-c", "exec >/cu-uosh-exec; /bin/echo exec-file"),
                       0, "", "", NULL) &&
        coreutil_check("uosh exec redirection file", CU_ARGS("/bin/cat", "/cu-uosh-exec"), 0, "exec-file\n", "", NULL);
    unlink("/cu-uosh-exec");
    ok &= coreutil_check("uosh compound commands",
                         CU_ARGS("/bin/uosh", "-c",
                                 "V=yes; if test \"$V\" = yes; then echo if-ok; else echo if-bad; fi; "
                                 "V=no; if test \"$V\" = yes; then echo if-bad; elif test \"$V\" = no; then "
                                 "echo elif-ok; fi; for item in one two; do echo \"loop-$item\"; done; "
                                 "ONCE=yes; while test \"$ONCE\" = yes; do echo while-ok; set ONCE=no; done"),
                         0, "if-ok\nelif-ok\nloop-one\nloop-two\nwhile-ok\n", "", NULL);
    ok &= coreutil_check(
        "uosh quoting and aliases",
        CU_ARGS("/bin/uosh", "-c", "echo \"a b\" '' '$HOME' \\$HOME; alias ll='echo alias-ok'; ll; type echo; type cd"),
        0, "a b  $HOME $HOME\nalias-ok\necho is /bin/echo\ncd is a shell builtin\n", "", NULL);

    const char *redirection = "/cu-uosh-redirection";
    unlink(redirection);
    ok &= coreutil_check("uosh redirections",
                         CU_ARGS("/bin/uosh", "-c",
                                 "echo first >/cu-uosh-redirection; echo second >>/cu-uosh-redirection; "
                                 "cat </cu-uosh-redirection; /bin/cat /no/such 2>&1 | cat"),
                         0, "first\nsecond\ncat: /no/such: No such file or directory\n", "", NULL);
    unlink(redirection);

    ok &= coreutil_write_fixture("/cu-uosh-stdin", "echo stdin-ok\n") &&
          coreutil_check("uosh stdin", CU_ARGS("/bin/uosh"), 0, "stdin-ok\n", "", "/cu-uosh-stdin");
    ok &= coreutil_write_fixture("/cu-uosh-source", "set SOURCED=yes\nreturn 4\necho source-bad\n") &&
          coreutil_check("uosh source", CU_ARGS("/bin/uosh", "-c", "source /cu-uosh-source; echo source-$SOURCED:$?"),
                         0, "source-yes:4\n", "", NULL);

    char availability_script[4096] = {0};
    char availability_output[4096] = {0};
    size_t script_length = 0;
    size_t output_length = 0;
    for (size_t i = 0; i < sizeof(coreutil_names) / sizeof(coreutil_names[0]); i++) {
        const char *name = coreutil_names[i];
        const int script_added = snprintf(availability_script + script_length,
                                          sizeof(availability_script) - script_length, "type %s || exit 1;", name);
        const int output_added = snprintf(availability_output + output_length,
                                          sizeof(availability_output) - output_length, "%s is /bin/%s\n", name, name);
        if (script_added < 0 || output_added < 0 ||
            (size_t)script_added >= sizeof(availability_script) - script_length ||
            (size_t)output_added >= sizeof(availability_output) - output_length) {
            ok = false;
            break;
        }
        script_length += (size_t)script_added;
        output_length += (size_t)output_added;
    }
    ok &= coreutil_check("uosh resolves every coreutil", CU_ARGS("/bin/uosh", "-c", availability_script), 0,
                         availability_output, "", NULL);

    ok &= coreutil_check("uosh command not found", CU_ARGS("/bin/uosh", "-c", "no-such-uosh-command"), 127, "",
                         "uosh: no-such-uosh-command: No such file or directory\n", NULL);
    const char *const passwd_exec_error = filesystem_type("/") == STATFS_FAT_MAGIC
                                              ? "uosh: /etc/passwd: Exec format error\n"
                                              : "uosh: /etc/passwd: Permission denied\n";
    ok &= coreutil_check("uosh command not executable", CU_ARGS("/bin/uosh", "-c", "/etc/passwd"), 126, "",
                         passwd_exec_error, NULL);
    ok &= coreutil_check("uosh duplicate WM exits", CU_ARGS("/bin/uosh", "-c", "/bin/wm.elf"), 1, NULL, NULL, NULL);
    ok &= coreutil_check("uosh duplicate init exits", CU_ARGS("/bin/uosh", "-c", "/bin/init"), 1, NULL, NULL, NULL);
    unlink("/cu-uosh-stdin");
    unlink("/cu-uosh-source");
    return ok;
}

static bool terminal_input_queue_ok(void)
{
    static uint8_t first[7000];
    static uint8_t second[7500];
    static uint8_t expected[1692];
    memset(first, 'a', sizeof(first));
    memset(second, 'b', sizeof(second));

    TermInputQueue queue = {0};
    if (!term_input_write(&queue, first, sizeof(first)))
        return false;
    term_input_advance(&queue, 6500);
    if (term_input_count(&queue) != 500 || term_input_contiguous(&queue) != 500 ||
        !term_input_write(&queue, second, sizeof(second)))
        return false;
    if (term_input_count(&queue) != 8000 || term_input_contiguous(&queue) != 1692)
        return false;

    memset(expected, 'a', 500);
    memset(expected + 500, 'b', sizeof(expected) - 500);
    if (memcmp(queue.bytes + queue.head, expected, sizeof(expected)) != 0)
        return false;
    term_input_advance(&queue, sizeof(expected));
    if (queue.head != 0 || term_input_count(&queue) != 6308 || term_input_contiguous(&queue) != 6308 ||
        memcmp(queue.bytes + queue.head, second + 1192, 6308) != 0)
        return false;
    term_input_advance(&queue, 6308);
    return term_input_count(&queue) == 0 && term_input_contiguous(&queue) == 0;
}

static bool scenario_terminal(void)
{
    if (!terminal_input_queue_ok()) {
        LOG_ERROR(LOG_SCOPE, "%s", "scenario terminal: wrapped input queue corrupted its contents");
        return false;
    }
    // This scenario has its own child lifecycle and does not test SIGCHLD.
    // Do not record the headless fan-out in the shared signal-history fixture.
    struct sigaction old_chld;
    struct sigaction default_chld = {0};
    if (sigaction(SIGCHLD, NULL, &old_chld) != 0 || sigaction(SIGCHLD, &default_chld, NULL) != 0)
        return false;
    const bool headless_ok = scenario_uosh_headless();
    (void)sigaction(SIGCHLD, &old_chld, NULL);
    g_sigchld_count = 0;
    if (!headless_ok)
        return false;
    int master = -1, slave = -1, pid = -1, status = 0;
    bool output = false, hung_up = false, reaped = false, ok = false;
    int terminal_read_error = 0;
    static char transcript[262144];
    size_t transcript_len = 0;
    struct winsize ws = {25, 80, 0, 0};
    if (openpty(&master, &slave, NULL, NULL, &ws) != 0)
        return false;

    struct termios tio;
    if (tcgetattr(slave, &tio) != 0)
        goto out;
    tio.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ECHONL);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    const int flags = fcntl(master, F_GETFL);
    if (tcsetattr(slave, TCSANOW, &tio) != 0 || flags < 0 || fcntl(master, F_SETFL, flags | O_NONBLOCK) != 0)
        goto out;

    pid = fork();
    if (pid < 0)
        goto out;
    if (pid == 0) {
        const bool ready = setsid() >= 0 && ioctl(slave, TIOCSCTTY, 0) == 0 && dup2(slave, 0) >= 0 &&
                           dup2(slave, 1) >= 0 && dup2(slave, 2) >= 0;
        close(master);
        if (slave > 2)
            close(slave);
        if (!ready)
            _exit(127);
        execl("/bin/uosh", "uosh", (char *)NULL);
        _exit(127);
    }
    close(slave);
    slave = -1;
#define SEND_LINE(line, delay)                                                                                         \
    pty_send_line(master, line, delay, transcript, sizeof(transcript), &transcript_len, &output)
    if (!SEND_LINE("cd /tmp\n", 20) || !SEND_LINE("pwd\n", 20) || !SEND_LINE("/bin/pwd\n", 20) ||
        !SEND_LINE("dash -c 'echo path-ok'\n", 50) || !SEND_LINE("cd /\n", 20) ||
        !SEND_LINE("/bin/jobtest.elf sleep 500 &\n", 50) || !SEND_LINE("/bin/jobtest.elf stop 0 &\n", 50) ||
        !SEND_LINE("jobs\n", 20) || !SEND_LINE("bg %5\n", 50) || !SEND_LINE("/bin/jobtest.elf stop 0 &\n", 50) ||
        !SEND_LINE("jobs\n", 20) || !SEND_LINE("fg %6\n", 100) ||
        !SEND_LINE("/bin/jobtest.elf sleep 50 | cat &\n", 50) || !SEND_LINE("sleep 0.7\n", 750) ||
        !SEND_LINE("jobs\n", 50) || !SEND_LINE("jobs\n", 20) || !SEND_LINE("fg %5\n", 50) ||
        !SEND_LINE("clear\n", 20) || !SEND_LINE("exit 0\n", 0))
        goto out;
#undef SEND_LINE

    for (int attempt = 0; attempt < 4000 && !hung_up; attempt++) {
        char buf[256];
        const int got = read(master, buf, sizeof(buf));
        if (got > 0) {
            output = true;
            if (transcript_len + (size_t)got < sizeof(transcript)) {
                memcpy(transcript + transcript_len, buf, (size_t)got);
                transcript_len += (size_t)got;
            }
            continue;
        }
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0 && errno == EAGAIN) {
            sleep_ms(2);
            continue;
        }
        if (got < 0 && errno == EIO) {
            hung_up = true;
            break;
        }
        terminal_read_error = got == 0 ? -999 : errno;
        break;
    }

    for (int attempt = 0; attempt < 500 && !reaped; attempt++) {
        const pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            reaped = true;
            break;
        }
        if (got < 0 && errno != EINTR)
            break;
        sleep_ms(2);
    }
    transcript[transcript_len] = '\0';
    int completed_sleep_reports = 0;
    static const char completed_sleep[] = "Done(0) /bin/jobtest.elf sleep 500";
    for (const char *at = transcript; (at = strstr(at, completed_sleep)) != NULL; at += sizeof(completed_sleep) - 1)
        completed_sleep_reports++;
    const bool jobs_ok = strstr(transcript, "Running") != NULL && strstr(transcript, "Stopped") != NULL &&
                         strstr(transcript, "Done(0) /bin/jobtest.elf sleep 500") != NULL &&
                         strstr(transcript, "Done(0) /bin/jobtest.elf sleep 50 | cat") != NULL &&
                         strstr(transcript, "Done(126)") == NULL && strstr(transcript, "\n/tmp\r\n") != NULL &&
                         strstr(transcript, "\npath-ok\r\n") != NULL && strstr(transcript, "\x1b[2J\x1b[H") != NULL &&
                         completed_sleep_reports == 1;
    ok = hung_up && output && jobs_ok && reaped && WIFEXITED(status) && WEXITSTATUS(status) == 0;

out:
    if (slave >= 0)
        close(slave);
    if (master >= 0)
        close(master);
    if (pid > 0 && !reaped) {
        (void)kill(-pid, SIGKILL);
        (void)waitpid(pid, NULL, 0);
    }
    if (!ok) {
        LOG_ERROR(LOG_SCOPE, "scenario terminal: output=%d hangup=%d reaped=%d status=%x read_error=%d bytes=%u",
                  output, hung_up, reaped, status, terminal_read_error, (unsigned int)transcript_len);
        static char plain[8192];
        size_t plain_len = 0;
        for (size_t i = 0; i < transcript_len && plain_len + 1 < sizeof(plain);) {
            if (transcript[i] == '\r') {
                while (i < transcript_len && transcript[i] != '\n')
                    i++;
                continue;
            }
            if (transcript[i] == '\x1b') {
                i++;
                while (i < transcript_len && !((transcript[i] >= 'A' && transcript[i] <= 'Z') ||
                                               (transcript[i] >= 'a' && transcript[i] <= 'z')))
                    i++;
                if (i < transcript_len)
                    i++;
                continue;
            }
            plain[plain_len++] = transcript[i++];
        }
        plain[plain_len] = '\0';
        LOG_ERROR(LOG_SCOPE, "scenario terminal results: %s", plain);
    }

    int recycle_master = -1, recycle_slave = -1;
    if (openpty(&recycle_master, &recycle_slave, NULL, NULL, NULL) != 0)
        return false;
    close(recycle_slave);
    close(recycle_master);
    return ok;
}

int main(int argc, char **argv)
{
    if (argc == 6 && strcmp(argv[5], EXEC_MARKER) == 0)
        return exec_image_check(argc, argv);

    bool live_persistence_active = false;
#ifdef DEBUG
    const bool live_persistence_ok = scenario_live_persistence(&live_persistence_active);
#else
    const bool live_persistence_ok = true;
#endif
    char live_persistence_summary[24] = {0};
    if (live_persistence_active)
        snprintf(live_persistence_summary, sizeof(live_persistence_summary), " live=%s",
                 live_persistence_ok ? "PASS" : "FAIL");

    const bool create_ok = scenario_create();
    const bool mutex_ok = scenario_mutex();
    const bool cond_ok = scenario_cond();
    const bool join_ok = scenario_join();
    const bool detach_ok = scenario_detach();
    const bool tls_ok = scenario_tls();
    const bool wavprobe_ok = scenario_wavprobe();
    const bool proc_ok = scenario_proc();
    const bool priv_ok = scenario_privilege();
    const bool exec_ok = scenario_exec();
    const bool zlib_ok = scenario_zlib();
    const bool dash_ok = scenario_dash() && scenario_dash_job_control();
    const bool make_ok = scenario_make();
    const bool coreutils_ok = scenario_coreutils();
    const bool net_ok = scenario_net();
    const bool curl_ok = scenario_curl();
    const bool sig_ok = scenario_signal();
    const bool fault_ok = scenario_fault();
    const bool child_ok = scenario_sigchld();
    const bool jobs_ok = scenario_jobctl();
    const bool time_ok = scenario_time();
    const bool pty_ok = scenario_pty();
    const bool libc_ok = scenario_libc();
    const bool stdio_ok = scenario_stdio();
    const bool filevm_ok = scenario_filevm();
    const bool unix_ok = scenario_unix();
    const bool term_ok = scenario_terminal();

    LOG_INFO(
        LOG_SCOPE,
        "thread self-test summary: create=%s mutex=%s cond=%s join=%s detach=%s tls=%s wavprobe=%s proc=%s priv=%s "
        "exec=%s net=%s curl=%s sig=%s fault=%s child=%s jobs=%s time=%s pty=%s libc=%s stdio=%s zlib=%s dash=%s "
        "make=%s coreutils=%s filevm=%s unix=%s term=%s%s",
        create_ok ? "PASS" : "FAIL", mutex_ok ? "PASS" : "FAIL", cond_ok ? "PASS" : "FAIL", join_ok ? "PASS" : "FAIL",
        detach_ok ? "PASS" : "FAIL", tls_ok ? "PASS" : "FAIL", wavprobe_ok ? "PASS" : "FAIL", proc_ok ? "PASS" : "FAIL",
        priv_ok ? "PASS" : "FAIL", exec_ok ? "PASS" : "FAIL", net_ok ? (g_net_skipped ? "SKIP" : "PASS") : "FAIL",
        curl_ok ? (g_curl_skipped ? "SKIP" : "PASS") : "FAIL", sig_ok ? "PASS" : "FAIL", fault_ok ? "PASS" : "FAIL",
        child_ok ? "PASS" : "FAIL", jobs_ok ? "PASS" : "FAIL", time_ok ? "PASS" : "FAIL", pty_ok ? "PASS" : "FAIL",
        libc_ok ? "PASS" : "FAIL", stdio_ok ? "PASS" : "FAIL", zlib_ok ? "PASS" : "FAIL", dash_ok ? "PASS" : "FAIL",
        make_ok ? "PASS" : "FAIL", coreutils_ok ? "PASS" : "FAIL", filevm_ok ? "PASS" : "FAIL",
        unix_ok ? "PASS" : "FAIL", term_ok ? "PASS" : "FAIL", live_persistence_summary);

    return (live_persistence_ok && create_ok && mutex_ok && cond_ok && join_ok && detach_ok && tls_ok && wavprobe_ok &&
            proc_ok && priv_ok && exec_ok && net_ok && curl_ok && sig_ok && fault_ok && child_ok && jobs_ok &&
            time_ok && pty_ok && libc_ok && stdio_ok && zlib_ok && dash_ok && make_ok && coreutils_ok && filevm_ok &&
            unix_ok && term_ok)
               ? 0
               : 1;
}
