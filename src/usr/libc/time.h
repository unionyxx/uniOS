#pragma once
#include <stddef.h>
#include <stdint.h>
#include <uapi/sysinfo.h>
#include <uapi/time.h>
#include <uapi/timeutil.h>

#ifdef __cplusplus
extern "C" {
#endif

int clock_gettime(clockid_t clockid, struct timespec *tp);
int nanosleep(const struct timespec *req, struct timespec *rem);

int64_t time_epoch_from_sys(const struct SysTime *t);
void time_sys_from_epoch(int64_t epoch, struct SysTime *out);

// DST-correct display offset in minutes for a zone (standard offset + rule)
// at a UTC instant.
int time_tz_offset_minutes(int rule, int std_minutes, int64_t utc_epoch);
int time_tz_rule_from_name(const char *name);
const char *time_tz_rule_name(int rule);

// Parse tz_std_offset/tz_rule from config text and apply the DST-correct
// offset to the kernel (SYS_SET_TIMEZONE). Returns the applied offset in
// minutes, or -1 when no valid zone is configured. Used by init at boot and
// by the timesync daemon to track DST transitions and config changes.
int time_apply_config_timezone(const char *config);

// "UTC", "UTC+02:00", "UTC-03:30".
void time_format_utc_offset(char *out, size_t out_size, int offset_minutes);

#ifdef __cplusplus
}
#endif
