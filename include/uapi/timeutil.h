#pragma once
#include <stdbool.h>
#include <stdint.h>

// Shared civil-time/epoch math and timezone DST rules. The kernel wallclock
// uses it to apply NTP/timezone offsets on top of the RTC; userspace (NTP
// client, timesync daemon, Settings city picker) uses it to convert epochs and
// evaluate zone rules. Pure integer arithmetic, no libc, C and C++ safe.
//
// Epoch is UNIX seconds (1970-01-01T00:00:00Z), proleptic Gregorian calendar.
// Algorithms after Howard Hinnant's public-domain chrono-compatible date
// library (days_from_civil / civil_from_days).

static inline int64_t timeutil_days_from_civil(int64_t y, unsigned m, unsigned d)
{
    // March-based year so the leap day lands at the year end.
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400); // [0, 399]
    const unsigned doy = (153u * (m > 2 ? m - 3 : m + 9) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static inline void timeutil_civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d)
{
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097); // [0, 146096]
    const unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const int64_t yy = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const unsigned mp = (5u * doy + 2u) / 153u;
    const unsigned dd = doy - (153u * mp + 2u) / 5u + 1u;
    const unsigned mm = mp < 10u ? mp + 3u : mp - 9u;
    *y = yy + (mm <= 2 ? 1 : 0);
    *m = mm;
    *d = dd;
}

static inline int64_t timeutil_epoch_from_civil(int64_t y, unsigned m, unsigned d, unsigned hh, unsigned mm,
                                                unsigned ss)
{
    return timeutil_days_from_civil(y, m, d) * 86400 + (int64_t)hh * 3600 + (int64_t)mm * 60 + (int64_t)ss;
}

static inline void timeutil_civil_from_epoch(int64_t t, int64_t *y, unsigned *m, unsigned *d, unsigned *hh,
                                             unsigned *mm, unsigned *ss)
{
    int64_t days = t / 86400;
    int64_t rem = t % 86400;
    if (rem < 0) {
        rem += 86400;
        days -= 1;
    }
    timeutil_civil_from_days(days, y, m, d);
    *hh = (unsigned)(rem / 3600);
    *mm = (unsigned)((rem % 3600) / 60);
    *ss = (unsigned)(rem % 60);
}

// Weekday of a civil date, 0 = Sunday. 1970-01-01 was a Thursday.
static inline unsigned timeutil_weekday(int64_t y, unsigned m, unsigned d)
{
    int64_t wd = (timeutil_days_from_civil(y, m, d) + 4) % 7;
    if (wd < 0)
        wd += 7;
    return (unsigned)wd;
}

// Day-of-month of the nth given weekday (0 = Sunday) in a month; n == 0 means
// the last one. Returns 0 when the nth occurrence does not exist that month.
static inline unsigned timeutil_nth_weekday(int64_t y, unsigned m, unsigned weekday, unsigned n)
{
    static const unsigned dim[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12)
        return 0;
    unsigned days = dim[m - 1];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
        days = 29;
    if (n == 0) {
        const unsigned wd_last = timeutil_weekday(y, m, days);
        return days - ((wd_last - weekday + 7u) % 7u);
    }
    const unsigned wd1 = timeutil_weekday(y, m, 1);
    const unsigned day = 1u + ((weekday - wd1 + 7u) % 7u) + 7u * (n - 1u);
    return day <= days ? day : 0;
}

// DST rule families for the city database (rootfs/usr/share/zoneinfo).
// Transitions are evaluated exactly at the UTC instant; southern-hemisphere
// rules wrap the year. Rules track the common current law (2026): zones that
// abolished DST (Mexico 2022, Brazil 2019, Russia 2014, Iran 2022, ...) use
// TIMEUTIL_TZ_NONE with their permanent offset.
enum
{
    TIMEUTIL_TZ_NONE = 0, // fixed offset, no DST
    TIMEUTIL_TZ_US,       // 2nd Sun Mar 02:00 std -> 1st Sun Nov 02:00 dst (US/Canada)
    TIMEUTIL_TZ_EU,       // last Sun Mar 01:00 UTC -> last Sun Oct 01:00 UTC
    TIMEUTIL_TZ_AU,       // 1st Sun Oct 02:00 std -> 1st Sun Apr 03:00 dst
    TIMEUTIL_TZ_NZ,       // last Sun Sep 02:00 std -> 1st Sun Apr 03:00 dst
    TIMEUTIL_TZ_CL,       // 1st Sun Sep 00:00 std -> 1st Sun Apr 00:00 dst (Chile)
    TIMEUTIL_TZ_EG,       // last Fri Apr 00:00 std -> last Fri Oct 00:00 dst (Egypt)
};

// Extra DST offset (0 or 3600 seconds) in effect at a UTC instant for a zone
// with the given standard offset and rule.
static inline int32_t timeutil_dst_offset_seconds(int rule, int32_t std_offset_seconds, int64_t utc_epoch)
{
    if (rule == TIMEUTIL_TZ_NONE)
        return 0;

    int64_t y;
    unsigned mo, d, hh, mm, ss;
    timeutil_civil_from_epoch(utc_epoch, &y, &mo, &d, &hh, &mm, &ss);

    int64_t start = 0;
    int64_t end = 0;
    bool wraps = false; // southern hemisphere: DST spans the new year

    switch (rule) {
        case TIMEUTIL_TZ_US: {
            const unsigned sd = timeutil_nth_weekday(y, 3, 0, 2);
            const unsigned ed = timeutil_nth_weekday(y, 11, 0, 1);
            start = timeutil_epoch_from_civil(y, 3, sd, 2, 0, 0) - std_offset_seconds;
            end = timeutil_epoch_from_civil(y, 11, ed, 2, 0, 0) - (std_offset_seconds + 3600);
            break;
        }
        case TIMEUTIL_TZ_EU: {
            const unsigned sd = timeutil_nth_weekday(y, 3, 0, 0);
            const unsigned ed = timeutil_nth_weekday(y, 10, 0, 0);
            start = timeutil_epoch_from_civil(y, 3, sd, 1, 0, 0);
            end = timeutil_epoch_from_civil(y, 10, ed, 1, 0, 0);
            break;
        }
        case TIMEUTIL_TZ_AU: {
            const unsigned sd = timeutil_nth_weekday(y, 10, 0, 1);
            const unsigned ed = timeutil_nth_weekday(y, 4, 0, 1);
            start = timeutil_epoch_from_civil(y, 10, sd, 2, 0, 0) - std_offset_seconds;
            end = timeutil_epoch_from_civil(y, 4, ed, 3, 0, 0) - (std_offset_seconds + 3600);
            wraps = true;
            break;
        }
        case TIMEUTIL_TZ_NZ: {
            const unsigned sd = timeutil_nth_weekday(y, 9, 0, 0);
            const unsigned ed = timeutil_nth_weekday(y, 4, 0, 1);
            start = timeutil_epoch_from_civil(y, 9, sd, 2, 0, 0) - std_offset_seconds;
            end = timeutil_epoch_from_civil(y, 4, ed, 3, 0, 0) - (std_offset_seconds + 3600);
            wraps = true;
            break;
        }
        case TIMEUTIL_TZ_CL: {
            const unsigned sd = timeutil_nth_weekday(y, 9, 0, 1);
            const unsigned ed = timeutil_nth_weekday(y, 4, 0, 1);
            start = timeutil_epoch_from_civil(y, 9, sd, 0, 0, 0) - std_offset_seconds;
            end = timeutil_epoch_from_civil(y, 4, ed, 0, 0, 0) - (std_offset_seconds + 3600);
            wraps = true;
            break;
        }
        case TIMEUTIL_TZ_EG: {
            const unsigned sd = timeutil_nth_weekday(y, 4, 5, 0);  // last Friday of April
            const unsigned ed = timeutil_nth_weekday(y, 10, 5, 0); // last Friday of October
            start = timeutil_epoch_from_civil(y, 4, sd, 0, 0, 0) - std_offset_seconds;
            end = timeutil_epoch_from_civil(y, 10, ed, 0, 0, 0) - (std_offset_seconds + 3600);
            break;
        }
        default:
            return 0;
    }

    const bool active = wraps ? (utc_epoch >= start || utc_epoch < end) : (utc_epoch >= start && utc_epoch < end);
    return active ? 3600 : 0;
}
