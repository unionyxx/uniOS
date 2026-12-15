#include <uapi/gui.h>
#include <uapi/syscalls.h>

#include "../libc/config_utils.h"
#include "../libc/log.h"
#include "../libc/ntp.h"
#include "../libc/string.h"
#include "../libc/syscall.h"
#include "../libc/time.h"
#include "../libc/unistd.h"

// Time sync daemon, spawned by init once the desktop is up. One maintenance
// cycle per minute: re-apply the configured zone (tracks DST flips and
// Settings edits) and sync NTP when enabled and due (immediately at startup,
// then hourly). Sleeps in 1-second slices so a Settings request-generation
// bump (NTP toggle / server change) takes effect within a second. Failures
// are silent and retried next cycle; a NIC-less boot simply idles.

static constexpr const char *SYSTEM_CONFIG_PATH = "/data/SYSTEM.CFG";
static constexpr const char *SYSTEM_BOOTSTRAP_CONFIG_PATH = "/etc/system.conf";
static constexpr uint32_t CYCLE_SECONDS = 60;
static constexpr uint64_t SYNC_INTERVAL_MS = 3600000;

static Registry *try_map_registry()
{
    const uint64_t reg_ptr = syscall1(SYS_SHM_MAP, 0);
    if (reg_ptr == 0 || reg_ptr == (uint64_t)-1)
        return nullptr;
    Registry *registry = (Registry *)reg_ptr;
    if (registry->magic != REGISTRY_MAGIC) {
        syscall1(SYS_SHM_UNMAP, 0);
        return nullptr;
    }
    return registry;
}

extern "C" int main()
{
    LOG_INFO("timesync", "daemon started");

    Registry *registry = nullptr;
    for (int attempt = 0; attempt < 500 && !registry; attempt++) {
        registry = try_map_registry();
        if (!registry)
            sleep_ms(10);
    }
    uint32_t seen_request = registry ? registry->time_sync_request_generation : 0;
    bool ever_synced = false;
    uint64_t last_sync_tick = 0;

    for (;;) {
        char config[768];
        const char *candidates[] = {SYSTEM_CONFIG_PATH, SYSTEM_BOOTSTRAP_CONFIG_PATH};
        const bool have_config = cfg_read_text_from_candidates(candidates, sizeof(candidates) / sizeof(candidates[0]),
                                                               config, sizeof(config));

        if (have_config)
            time_apply_config_timezone(config);

        bool enabled = true;
        char server[64];
        strlcpy(server, NTP_DEFAULT_SERVER, sizeof(server));
        if (have_config) {
            enabled = cfg_flag_enabled(config, "ntp_enabled", true);
            char value[64];
            if (cfg_line_value(config, "ntp_server", value, sizeof(value)) && value[0])
                strlcpy(server, value, sizeof(server));
        }

        const uint64_t now = get_ticks();
        if (enabled && (!ever_synced || now - last_sync_tick >= SYNC_INTERVAL_MS)) {
            uint64_t epoch = 0;
            if (ntp_sync(server, &epoch) == 0) {
                ever_synced = true;
                last_sync_tick = get_ticks();
                gui_time_sync_publish(registry, epoch);
                LOG_INFO("timesync", "clock synchronized with %s", server);
            }
        }

        for (uint32_t i = 0; i < CYCLE_SECONDS; i++) {
            sleep_ms(1000);
            if (!registry)
                registry = try_map_registry();
            if (registry && registry->time_sync_request_generation != seen_request) {
                seen_request = registry->time_sync_request_generation;
                break;
            }
        }
    }

    return 0;
}
