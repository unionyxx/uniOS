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
int clock_getres(clockid_t clockid, struct timespec *res);
int clock_nanosleep(clockid_t clockid, int flags, const struct timespec *req, struct timespec *rem);
int nanosleep(const struct timespec *req, struct timespec *rem);

// Broken-down time, in the range of the fields the civil calendar defines.
struct tm
{
    int tm_sec;
    int tm_min;
    int tm_hour;
    int tm_mday;
    int tm_mon;          // 0 = January
    int tm_year;         // years since 1900
    int tm_wday;         // 0 = Sunday
    int tm_yday;         // 0-based day of the year
    int tm_isdst;        // positive in daylight saving time, 0 outside it, negative when unknown
    long tm_gmtoff;      // seconds east of UTC of this broken-down time
    const char *tm_zone; // abbreviation of the zone that produced it
};

// The current UTC time in seconds.
time_t time(time_t *result);
// Conversions between a time and its fields. The _r forms fill `result`; the
// others share one buffer.
struct tm *gmtime_r(const time_t *timep, struct tm *result);
struct tm *gmtime(const time_t *timep);
// Uses the zone chosen by tzset.
struct tm *localtime_r(const time_t *timep, struct tm *result);
struct tm *localtime(const time_t *timep);
// Interprets the fields of `tm` as local time, or as UTC, normalizes
// out-of-range fields, and completes the weekday, day of year and zone. A
// time that cannot be expressed in local time returns (time_t)-1.
time_t mktime(struct tm *tm);
time_t timegm(struct tm *tm);
// "Sun Sep 16 01:03:52 1973\n" into a buffer of at least 26 bytes.
char *asctime_r(const struct tm *tm, char *buf);
char *asctime(const struct tm *tm);
char *ctime_r(const time_t *timep, char *buf);
char *ctime(const time_t *timep);
// The difference in seconds, as a double.
double difftime(time_t a, time_t b);
// Formats `tm` with the C conversions plus %e %F %G %k %l %R %s %T %V %z %Z.
// Returns the number of bytes written, or 0 when they do not fit.
size_t strftime(char *s, size_t maxsize, const char *format, const struct tm *tm);

// Chooses the local zone: the POSIX TZ string when TZ is set ("UTC",
// "EST5", "CET-1:00", "EST5EDT,M3.2.0,M11.1.0"), otherwise the system's
// tz_rule, tz_std_offset and tz_city settings. An invalid TZ means UTC.
void tzset(void);
extern long timezone;   // seconds west of UTC of standard time
extern int daylight;    // nonzero when the zone has daylight saving rules
extern char *tzname[2]; // standard and daylight abbreviations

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
