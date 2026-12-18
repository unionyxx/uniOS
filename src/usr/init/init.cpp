#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <uapi/gui.h>
#include <uapi/syscalls.h>

#include "../libc/config_utils.h"
#include "../libc/log.h"
#include "../libc/syscall.h"
#include "../libc/time.h"
#include "../libc/unistd.h"

static constexpr const char *SYSTEM_CONFIG_PATH = "/data/SYSTEM.CFG";
static constexpr const char *SYSTEM_BOOTSTRAP_CONFIG_PATH = "/etc/system.conf";

struct RecoveryBackoff
{
    uint32_t delay_ms = 250;
    uint64_t last_restart_ms = 0;
};

static RecoveryBackoff g_desktop_recovery;
static RecoveryBackoff g_menubar_recovery;
static RecoveryBackoff g_dock_recovery;

static int acquire_init_singleton()
{
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    // An abstract name exists only while its owner holds the socket. Unlike a
    // pathname lock, it cannot go stale when init exits or is killed.
    static constexpr char name[] = "unios.init";
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path + 1, name, sizeof(name) - 1);
    const socklen_t address_len = offsetof(sockaddr_un, sun_path) + 1 + sizeof(name) - 1;
    if (bind(fd, reinterpret_cast<const sockaddr *>(&address), address_len) == 0)
        return fd;

    const int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static void recovery_note_attempt(RecoveryBackoff &recovery)
{
    recovery.last_restart_ms = get_ticks();
}

static uint32_t recovery_next_delay(RecoveryBackoff &recovery)
{
    recovery_note_attempt(recovery);
    const uint32_t delay = recovery.delay_ms;
    if (recovery.delay_ms < 4000)
        recovery.delay_ms *= 2;
    return delay;
}

static void recovery_settle_if_stable(RecoveryBackoff &recovery)
{
    if (recovery.last_restart_ms != 0 && get_ticks() - recovery.last_restart_ms >= 30000)
        recovery.delay_ms = 250;
}

static bool load_system_config(char *out, size_t out_size)
{
    const char *candidates[] = {SYSTEM_CONFIG_PATH, SYSTEM_BOOTSTRAP_CONFIG_PATH};
    return cfg_read_text_from_candidates(candidates, sizeof(candidates) / sizeof(candidates[0]), out, out_size);
}

static int spawn_process(const char *label, const char *path)
{
    LOG_INFO("init", "spawning %s (%s)", label, path);
    int pid = fork();
    if (pid == 0) {
        execl(path, path, static_cast<char *>(nullptr));
        exit(127);
    }
    if (pid < 0)
        LOG_ERROR("init", "failed to spawn %s", label);
    return pid;
}

static void terminate_child(int &pid, const char *label)
{
    if (pid <= 0)
        return;
    LOG_WARN("init", "stopping %s (pid %d)", label, pid);
    const pid_t child = pid;
    syscall2(SYS_KILL, (uint64_t)child, SIGTERM);

    int status = 0;
    bool reaped = false;
    for (unsigned attempt = 0; attempt < 25; attempt++) {
        const pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child || (result < 0 && errno == ECHILD)) {
            reaped = true;
            break;
        }
        if (result < 0 && errno != EINTR)
            break;
        sleep_ms(10);
    }
    if (!reaped) {
        syscall2(SYS_KILL, (uint64_t)child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
    }
    pid = -1;
}

static Registry *wait_for_desktop_registry()
{
    syscall1(SYS_SHM_UNMAP, 0);

    Registry *registry = nullptr;
    // A cold FAT32 live root may need to read large assets from slow USB media.
    // Keep the wait bounded, but do not start duplicate WMs while that I/O is
    // still making progress.
    for (int attempt = 0; attempt < 3000; attempt++) {
        if (!registry) {
            uint64_t reg_ptr = syscall1(SYS_SHM_MAP, 0);
            if (reg_ptr != 0 && reg_ptr != (uint64_t)-1)
                registry = (Registry *)reg_ptr;
        }

        if (registry && registry->magic == REGISTRY_MAGIC && gui_shm_id_is_valid(registry->mb_shm_id) &&
            gui_shm_id_is_valid(registry->dk_shm_id))
            return registry;

        sleep_ms(10);
    }

    return nullptr;
}

static bool start_desktop(int &wm_pid, int &menubar_pid, int &dock_pid)
{
    wm_pid = spawn_process("window manager", "/bin/wm.elf");
    if (wm_pid < 0)
        return false;

    Registry *registry = wait_for_desktop_registry();
    if (!registry) {
        LOG_WARN("init", "window manager did not publish a ready registry");
        return false;
    }

    menubar_pid = spawn_process("menubar", "/bin/menubar.elf");
    dock_pid = spawn_process("dock", "/bin/dock.elf");
    sleep_ms(20);

    // A failed fork leaves pid -1, which the supervisor can never match to a
    // reaped child; report failure so the whole desktop is retried.
    if (menubar_pid < 0 || dock_pid < 0)
        return false;
    return true;
}

static void start_desktop_until_ready(int &wm_pid, int &menubar_pid, int &dock_pid)
{
    recovery_note_attempt(g_desktop_recovery);
    while (!start_desktop(wm_pid, menubar_pid, dock_pid)) {
        terminate_child(menubar_pid, "menubar");
        terminate_child(dock_pid, "dock");
        terminate_child(wm_pid, "window manager");
        const uint32_t delay = recovery_next_delay(g_desktop_recovery);
        LOG_WARN("init", "desktop restart failed; retrying in %u ms", delay);
        sleep_ms(delay);
    }
}

extern "C" int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    const int singleton_fd = acquire_init_singleton();
    if (singleton_fd < 0) {
        if (errno == EADDRINUSE)
            LOG_ERROR("init", "already running: %s", strerror(errno));
        else
            LOG_ERROR("init", "singleton socket failed: %s", strerror(errno));
        return 1;
    }
    (void)singleton_fd;

    LOG_INFO("init", "starting userspace");

    // The environment every desktop process inherits. Anything the kernel
    // passed along (a later init= argument, say) wins.
    setenv("PATH", "/bin:/usr/bin", 0);
    setenv("HOME", "/Users/root", 0);
    setenv("USER", "root", 0);
    setenv("SHELL", "/bin/uosh", 0);
    setenv("TERM", "unios", 0);

    int wm_pid = -1;
    int menubar_pid = -1;
    int dock_pid = -1;
    start_desktop_until_ready(wm_pid, menubar_pid, dock_pid);

#ifdef DEBUG
    LOG_INFO("init", "desktop shell ready at %llu ms", (unsigned long long)get_ticks());
    // Let the WM finish cold-loading its assets before debug binaries add more
    // filesystem traffic. This matters on live USB, where starting every test
    // alongside the desktop can starve both the WM and network self-test.
    spawn_process("threadtest", "/bin/threadtest.elf");
    spawn_process("posixtest", "/bin/posixtest.elf");
    if (access("/poweroff-smoke-request", F_OK) == 0)
        spawn_process("poweroff smoke", "/bin/poweroff-smoke.elf");
#endif

    char config_buf[768];
    bool launch_terminal = false;
    if (load_system_config(config_buf, sizeof(config_buf))) {
        launch_terminal = cfg_flag_enabled(config_buf, "launch_terminal_on_boot", false);
        // Apply the configured display zone before the first desktop frames
        // so the menubar clock starts in local time; the timesync daemon
        // keeps it correct afterwards (DST flips, NTP discipline).
        time_apply_config_timezone(config_buf);
    }

    if (launch_terminal) {
        spawn_process("terminal", "/bin/terminal.elf");
    }

    // Always spawned: the daemon idles when NTP is disabled and still tracks
    // the configured zone, so the Settings toggle needs no process management.
    spawn_process("timesync", "/bin/timesync.elf");

    int status = 0;
    while (true) {
        int pid = waitpid(-1, &status, 0);
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            sleep_ms(250);
            continue;
        }

        if (pid == wm_pid) {
            LOG_WARN("init", "window manager exited with status %d; restarting desktop", WEXITSTATUS(status));
            wm_pid = -1;
            terminate_child(menubar_pid, "menubar");
            terminate_child(dock_pid, "dock");
            const uint32_t delay = recovery_next_delay(g_desktop_recovery);
            LOG_WARN("init", "desktop retry in %u ms", delay);
            sleep_ms(delay);
            start_desktop_until_ready(wm_pid, menubar_pid, dock_pid);
        } else if (pid == menubar_pid) {
            const uint32_t delay = recovery_next_delay(g_menubar_recovery);
            LOG_WARN("init", "menubar exited with status %d; restarting in %u ms", WEXITSTATUS(status), delay);
            sleep_ms(delay);
            menubar_pid = spawn_process("menubar", "/bin/menubar.elf");
        } else if (pid == dock_pid) {
            const uint32_t delay = recovery_next_delay(g_dock_recovery);
            LOG_WARN("init", "dock exited with status %d; restarting in %u ms", WEXITSTATUS(status), delay);
            sleep_ms(delay);
            dock_pid = spawn_process("dock", "/bin/dock.elf");
        } else {
            LOG_INFO("init", "child pid %d exited with status %d", pid, WEXITSTATUS(status));
        }

        recovery_settle_if_stable(g_desktop_recovery);
        recovery_settle_if_stable(g_menubar_recovery);
        recovery_settle_if_stable(g_dock_recovery);
        sleep_ms(50);
    }

    return 0;
}
