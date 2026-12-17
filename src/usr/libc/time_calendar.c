#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <uapi/syscalls.h>

#include "config_utils.h"
#include "err.h"
#include "syscall.h"
#include "time.h"

#define SECONDS_PER_DAY 86400

long timezone = 0;
int daylight = 0;
char *tzname[2] = {(char *)"UTC", (char *)"UTC"};

// ---- the local zone ---------------------------------------------------------

// A daylight-saving transition rule of a POSIX TZ string.
typedef struct
{
    char kind;       // 'M': month.week.weekday; 'J': Julian day without leap days; 'D': day counting leap days
    uint8_t month;   // 1..12 for 'M'
    uint8_t week;    // 1..5 for 'M', 5 meaning the last one
    uint8_t weekday; // 0 = Sunday for 'M'
    int32_t day;     // 1..365 for 'J', 0..365 for 'D'
    int32_t seconds; // local time of the transition, seconds into the day
} TzRule;

// The local civil-time zone: a standard offset east of UTC and, when it has
// daylight saving time, either one of the rule families shared with the
// kernel (uapi/timeutil.h) or the transition rules of a POSIX TZ string.
typedef struct
{
    char standard[16];
    char summer[16];
    int32_t std_offset; // seconds east of UTC
    bool has_dst;
    int32_t dst_offset;
    bool posix;
    int family; // TIMEUTIL_TZ_*, when !posix
    TzRule start;
    TzRule end;
} TzZone;

static TzZone g_zone;
static bool g_zone_ready;
static bool g_zone_from_env;
static char *g_zone_tz;

static const TzRule k_us_start = {'M', 3, 2, 0, 0, 2 * 3600};
static const TzRule k_us_end = {'M', 11, 1, 0, 0, 2 * 3600};

static void utc_zone(TzZone *zone)
{
    memset(zone, 0, sizeof(*zone));
    memcpy(zone->standard, "UTC", 4);
    zone->posix = true;
}

static bool parse_name(const char **text, char *out)
{
    const char *p = *text;
    size_t length = 0;
    if (*p == '<') {
        p++;
        while (*p && *p != '>') {
            if (length < sizeof(g_zone.standard) - 1)
                out[length++] = *p;
            p++;
        }
        if (*p != '>')
            return false;
        p++;
    } else {
        while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) {
            if (length < sizeof(g_zone.standard) - 1)
                out[length++] = *p;
            p++;
        }
    }
    out[length] = '\0';
    *text = p;
    return length >= 3;
}

// A signed number of at most two digits, or -1.
static int parse_two(const char **text)
{
    const char *p = *text;
    if (*p < '0' || *p > '9')
        return -1;
    int value = *p++ - '0';
    if (*p >= '0' && *p <= '9')
        value = value * 10 + (*p++ - '0');
    *text = p;
    return value;
}

// A POSIX offset is the time added to local time to get UTC.
static bool parse_offset(const char **text, int32_t *out)
{
    const char *p = *text;
    bool negative = false;
    if (*p == '-' || *p == '+')
        negative = *p++ == '-';
    const int hours = parse_two(&p);
    if (hours < 0)
        return false;
    int minutes = 0;
    int seconds = 0;
    if (*p == ':') {
        p++;
        minutes = parse_two(&p);
        if (minutes < 0)
            return false;
        if (*p == ':') {
            p++;
            seconds = parse_two(&p);
            if (seconds < 0)
                return false;
        }
    }
    if (hours > 24 || minutes > 59 || seconds > 59)
        return false;
    *out = (negative ? -1 : 1) * (hours * 3600 + minutes * 60 + seconds);
    *text = p;
    return true;
}

// A number of at most three digits, or -1.
static int parse_three(const char **text)
{
    const char *p = *text;
    if (*p < '0' || *p > '9')
        return -1;
    int value = 0;
    int digits = 0;
    while (digits < 3 && *p >= '0' && *p <= '9') {
        value = value * 10 + (*p++ - '0');
        digits++;
    }
    *text = p;
    return value;
}

static bool parse_rule(const char **text, TzRule *rule)
{
    const char *p = *text;
    memset(rule, 0, sizeof(*rule));
    rule->seconds = 2 * 3600;
    if (*p == 'M') {
        p++;
        const int month = parse_two(&p);
        if (month < 1 || month > 12 || *p++ != '.')
            return false;
        const int week = parse_two(&p);
        if (week < 1 || week > 5 || *p++ != '.')
            return false;
        const int weekday = parse_two(&p);
        if (weekday < 0 || weekday > 6)
            return false;
        rule->kind = 'M';
        rule->month = (uint8_t)month;
        rule->week = (uint8_t)week;
        rule->weekday = (uint8_t)weekday;
    } else if (*p == 'J') {
        p++;
        const int day = parse_three(&p);
        if (day < 1 || day > 365)
            return false;
        rule->kind = 'J';
        rule->day = day;
    } else {
        const int day = parse_three(&p);
        if (day < 0 || day > 365)
            return false;
        rule->kind = 'D';
        rule->day = day;
    }
    if (*p == '/') {
        p++;
        int32_t at = 0;
        if (!parse_offset(&p, &at))
            return false;
        rule->seconds = at;
    }
    *text = p;
    return true;
}

// std[offset[dst[offset][,start[/time],end[/time]]]]
static bool parse_posix_tz(const char *text, TzZone *zone)
{
    memset(zone, 0, sizeof(*zone));
    zone->posix = true;
    if (!parse_name(&text, zone->standard))
        return false;
    if (*text == '\0') { // a bare name such as "UTC" is UTC
        return true;
    }
    int32_t posix_std = 0;
    if (!parse_offset(&text, &posix_std))
        return false;
    zone->std_offset = -posix_std;
    if (*text == '\0')
        return true;
    if (!parse_name(&text, zone->summer))
        return false;
    zone->has_dst = true;
    zone->dst_offset = zone->std_offset + 3600;
    if (*text == '\0') { // "EST5EDT": the default rules are those of the US
        zone->start = k_us_start;
        zone->end = k_us_end;
        return true;
    }
    if (*text != ',') {
        int32_t posix_dst = 0;
        if (!parse_offset(&text, &posix_dst))
            return false;
        zone->dst_offset = -posix_dst;
    }
    if (*text != ',')
        return false;
    text++;
    if (!parse_rule(&text, &zone->start) || *text != ',')
        return false;
    text++;
    if (!parse_rule(&text, &zone->end))
        return false;
    return *text == '\0';
}

// The system zone as the settings name it.
static void load_system_zone(TzZone *zone)
{
    utc_zone(zone);
    zone->posix = false;

    static const char *const candidates[] = {"/data/SYSTEM.CFG", "/etc/system.conf"};
    char config[1024];
    if (!cfg_read_text_from_candidates(candidates, 2, config, sizeof(config)))
        return;
    char value[32];
    if (!cfg_line_value(config, "tz_std_offset", value, sizeof(value)))
        return;
    const int std_minutes = atoi(value);
    if (std_minutes < -14 * 60 || std_minutes > 14 * 60)
        return;
    zone->std_offset = std_minutes * 60;
    if (cfg_line_value(config, "tz_rule", value, sizeof(value)))
        zone->family = time_tz_rule_from_name(value);
    zone->has_dst = zone->family != TIMEUTIL_TZ_NONE;
    zone->dst_offset = zone->std_offset + 3600;
    if (cfg_line_value(config, "tz_city", value, sizeof(value)) && value[0])
        snprintf(zone->standard, sizeof(zone->standard), "%s", value);
    else
        time_format_utc_offset(zone->standard, sizeof(zone->standard), std_minutes);
}

static bool is_leap_year(int64_t year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

// Seconds of local standard time from the epoch at the transition, in
// `year`.
static int64_t rule_local_epoch(const TzRule *rule, int64_t year)
{
    int64_t day_of_year = 0;
    if (rule->kind == 'M') {
        // Week 5 means the last occurrence when there is no fifth one.
        const int64_t first_of_month = timeutil_days_from_civil(year, rule->month, 1);
        const int64_t day_of_month =
            timeutil_nth_weekday(year, rule->month, rule->weekday, rule->week == 5 ? 0 : rule->week);
        day_of_year = first_of_month + day_of_month - 1 - timeutil_days_from_civil(year, 1, 1);
    } else if (rule->kind == 'J') {
        // J numbers skip February 29.
        day_of_year = rule->day - 1 + ((rule->day >= 60 && is_leap_year(year)) ? 1 : 0);
    } else {
        day_of_year = rule->day;
    }
    return timeutil_days_from_civil(year, 1, 1) * SECONDS_PER_DAY + day_of_year * SECONDS_PER_DAY + rule->seconds;
}

// Whether daylight saving time is in effect at the UTC instant `t`.
static bool zone_summer_time(const TzZone *zone, int64_t t)
{
    if (!zone->has_dst)
        return false;
    if (!zone->posix)
        return timeutil_dst_offset_seconds(zone->family, zone->std_offset, t) != 0;

    // The rules are stated in standard and summer local time; the year they
    // belong to is taken from local standard time.
    int64_t year;
    unsigned month, day, hour, minute, second;
    timeutil_civil_from_epoch(t + zone->std_offset, &year, &month, &day, &hour, &minute, &second);
    const int64_t start = rule_local_epoch(&zone->start, year) - zone->std_offset;
    const int64_t end = rule_local_epoch(&zone->end, year) - zone->dst_offset;
    return start < end ? (t >= start && t < end) : (t >= start || t < end);
}

static long zone_offset_at(const TzZone *zone, int64_t t, bool *summer)
{
    *summer = zone_summer_time(zone, t);
    return *summer ? zone->dst_offset : zone->std_offset;
}

void tzset(void)
{
    TzZone zone;
    const char *tz = getenv("TZ");
    const bool from_env = tz != NULL;
    if (g_zone_ready && g_zone_from_env == from_env && (!from_env || (g_zone_tz && strcmp(g_zone_tz, tz) == 0)))
        return;

    if (from_env) {
        if (!parse_posix_tz(tz, &zone))
            utc_zone(&zone);
    } else {
        load_system_zone(&zone);
    }
    g_zone = zone;
    g_zone_from_env = from_env;
    if (from_env) {
        char *copy = strdup(tz);
        free(g_zone_tz);
        g_zone_tz = copy;
        // An allocation failure merely reparses on the next conversion.
        g_zone_ready = copy != NULL;
    } else {
        free(g_zone_tz);
        g_zone_tz = NULL;
        g_zone_ready = true;
    }
    tzname[0] = g_zone.standard;
    tzname[1] = g_zone.has_dst ? g_zone.summer : g_zone.standard;
    timezone = -g_zone.std_offset;
    daylight = g_zone.has_dst ? 1 : 0;
}

// ---- conversions -----------------------------------------------------------

static void civil_to_tm(int64_t local, long gmtoff, const char *zone, bool summer, struct tm *out)
{
    int64_t year;
    unsigned month, day, hour, minute, second;
    timeutil_civil_from_epoch(local, &year, &month, &day, &hour, &minute, &second);
    out->tm_sec = (int)second;
    out->tm_min = (int)minute;
    out->tm_hour = (int)hour;
    out->tm_mday = (int)day;
    out->tm_mon = (int)month - 1;
    out->tm_year = (int)(year - 1900);
    out->tm_wday = (int)timeutil_weekday(year, month, day);
    out->tm_yday = (int)(timeutil_days_from_civil(year, month, day) - timeutil_days_from_civil(year, 1, 1));
    out->tm_isdst = summer ? 1 : 0;
    out->tm_gmtoff = gmtoff;
    out->tm_zone = zone;
}

// Reads the fields as if they were UTC and writes them back normalized; the
// result is the time they name.
static int64_t normalize(struct tm *tm)
{
    const int64_t year = (int64_t)tm->tm_year + 1900 + (tm->tm_mon >= 0 ? tm->tm_mon / 12 : (tm->tm_mon - 11) / 12);
    const int month = tm->tm_mon >= 0 ? tm->tm_mon % 12 : 11 + (tm->tm_mon + 1) % 12;
    const int64_t t = timeutil_epoch_from_civil(year, (unsigned)(month + 1), 1, 0, 0, 0) +
                      ((int64_t)tm->tm_mday - 1) * SECONDS_PER_DAY + (int64_t)tm->tm_hour * 3600 +
                      (int64_t)tm->tm_min * 60 + tm->tm_sec;
    int64_t civil_year;
    unsigned m, d, h, mi, s;
    timeutil_civil_from_epoch(t, &civil_year, &m, &d, &h, &mi, &s);
    tm->tm_year = (int)(civil_year - 1900);
    tm->tm_mon = (int)m - 1;
    tm->tm_mday = (int)d;
    tm->tm_hour = (int)h;
    tm->tm_min = (int)mi;
    tm->tm_sec = (int)s;
    return t;
}

time_t time(time_t *result)
{
    const time_t now = (time_t)ret_i64((int64_t)syscall0(SYS_GET_UTC_EPOCH));
    if (result)
        *result = now;
    return now;
}

struct tm *gmtime_r(const time_t *timep, struct tm *result)
{
    if (!timep || !result)
        return NULL;
    civil_to_tm(*timep, 0, "UTC", false, result);
    return result;
}

struct tm *localtime_r(const time_t *timep, struct tm *result)
{
    if (!timep || !result)
        return NULL;
    if (!g_zone_ready)
        tzset();
    bool summer;
    const long offset = zone_offset_at(&g_zone, *timep, &summer);
    civil_to_tm(*timep + offset, offset, summer ? g_zone.summer : g_zone.standard, summer, result);
    return result;
}

time_t mktime(struct tm *tm)
{
    if (!tm)
        return -1;
    if (!g_zone_ready)
        tzset();
    const int wanted = tm->tm_isdst;
    const int64_t plain = normalize(tm);

    // Each offset gives one candidate; it is the answer when the zone really
    // uses that offset at that instant. A local time that falls in a gap has
    // no such candidate under one of the offsets, and one that falls in an
    // overlap has two, where the caller's tm_isdst picks.
    time_t answer = -1;
    time_t fallback = -1;
    const long offsets[2] = {g_zone.std_offset, g_zone.has_dst ? g_zone.dst_offset : g_zone.std_offset};
    for (int i = 0; i < 2; i++) {
        if (i == 1 && offsets[1] == offsets[0])
            continue;
        const time_t candidate = (time_t)(plain - offsets[i]);
        bool summer;
        if (zone_offset_at(&g_zone, candidate, &summer) != offsets[i])
            continue;
        if (wanted >= 0 && (summer ? 1 : 0) != (wanted != 0)) {
            fallback = candidate;
            continue;
        }
        answer = candidate;
        break;
    }
    if (answer < 0)
        answer = fallback;
    if (answer >= 0)
        localtime_r(&answer, tm);
    return answer;
}

time_t timegm(struct tm *tm)
{
    if (!tm)
        return -1;
    const int64_t t = normalize(tm);
    civil_to_tm(t, 0, "UTC", false, tm);
    return (time_t)t;
}

static struct tm g_shared_tm;

struct tm *gmtime(const time_t *timep)
{
    return gmtime_r(timep, &g_shared_tm);
}

struct tm *localtime(const time_t *timep)
{
    return localtime_r(timep, &g_shared_tm);
}

static const char *const k_weekdays[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const k_months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static const char *const k_weekdays_long[7] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                               "Thursday", "Friday", "Saturday"};
static const char *const k_months_long[12] = {"January", "February", "March",     "April",   "May",      "June",
                                              "July",    "August",   "September", "October", "November", "December"};

char *asctime_r(const struct tm *tm, char *buf)
{
    if (!tm || !buf)
        return NULL;
    const unsigned weekday = tm->tm_wday >= 0 && tm->tm_wday <= 6 ? (unsigned)tm->tm_wday : 0;
    const unsigned month = tm->tm_mon >= 0 && tm->tm_mon <= 11 ? (unsigned)tm->tm_mon : 0;
    snprintf(buf, 26, "%.3s %.3s%3d %.2d:%.2d:%.2d %d\n", k_weekdays[weekday], k_months[month], tm->tm_mday,
             tm->tm_hour, tm->tm_min, tm->tm_sec, tm->tm_year + 1900);
    return buf;
}

char *asctime(const struct tm *tm)
{
    static char buffer[26];
    return asctime_r(tm, buffer);
}

char *ctime_r(const time_t *timep, char *buf)
{
    struct tm broken;
    return asctime_r(localtime_r(timep, &broken), buf);
}

char *ctime(const time_t *timep)
{
    static char buffer[26];
    return ctime_r(timep, buffer);
}

double difftime(time_t a, time_t b)
{
    return (double)a - (double)b;
}

// ---- formatting ------------------------------------------------------------

typedef struct
{
    char *out;
    size_t capacity;
    size_t used;
    bool overflow;
} Out;

static void put(Out *out, const char *text, size_t length)
{
    if (out->used + length < out->capacity) {
        memcpy(out->out + out->used, text, length);
        out->used += length;
    } else {
        out->overflow = true;
    }
}

static void puts_(Out *out, const char *text)
{
    put(out, text, strlen(text));
}

// `value` in decimal, zero-padded to `width` digits.
static void put_number(Out *out, long value, int width)
{
    char digits[24];
    int length = 0;
    unsigned long magnitude = value < 0 ? 0UL - (unsigned long)value : (unsigned long)value;
    do {
        digits[length++] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    while (length < width)
        digits[length++] = '0';
    if (value < 0)
        digits[length++] = '-';
    while (length > 0)
        put(out, &digits[--length], 1);
}

static void put_space_number(Out *out, int value)
{
    if (value < 10)
        put(out, " ", 1);
    put_number(out, value, 0);
}

// Number of ISO 8601 weeks in a year: 53 when it starts on a Thursday or a
// leap year starts on a Wednesday.
static int iso_weeks_in_year(int64_t year)
{
    const int weekday = (int)(((year + year / 4 - year / 100 + year / 400) % 7) + 7) % 7; // 0 = Sunday? January 1
    const int previous = (int)((((year - 1) + (year - 1) / 4 - (year - 1) / 100 + (year - 1) / 400) % 7) + 7) % 7;
    return weekday == 4 || previous == 3 ? 53 : 52;
}

size_t strftime(char *s, size_t maxsize, const char *format, const struct tm *tm)
{
    if (!s || !format || !tm || maxsize == 0)
        return 0;
    Out out = {s, maxsize, 0, false};
    for (const char *f = format; *f && !out.overflow; f++) {
        if (*f != '%') {
            put(&out, f, 1);
            continue;
        }
        f++;
        // Locale-dependent alternatives fall back to the plain conversion.
        if (*f == 'E' || *f == 'O')
            f++;
        const int year = tm->tm_year + 1900;
        const unsigned weekday = tm->tm_wday >= 0 && tm->tm_wday <= 6 ? (unsigned)tm->tm_wday : 0;
        const unsigned month = tm->tm_mon >= 0 && tm->tm_mon <= 11 ? (unsigned)tm->tm_mon : 0;
        char text[64];
        switch (*f) {
            case 'a':
                puts_(&out, k_weekdays[weekday]);
                break;
            case 'A':
                puts_(&out, k_weekdays_long[weekday]);
                break;
            case 'b':
            case 'h':
                puts_(&out, k_months[month]);
                break;
            case 'B':
                puts_(&out, k_months_long[month]);
                break;
            case 'c':
                strftime(text, sizeof(text), "%a %b %e %H:%M:%S %Y", tm);
                puts_(&out, text);
                break;
            case 'C':
                put_number(&out, year / 100, 2);
                break;
            case 'd':
                put_number(&out, tm->tm_mday, 2);
                break;
            case 'D':
                strftime(text, sizeof(text), "%m/%d/%y", tm);
                puts_(&out, text);
                break;
            case 'e':
                put_space_number(&out, tm->tm_mday);
                break;
            case 'F':
                strftime(text, sizeof(text), "%Y-%m-%d", tm);
                puts_(&out, text);
                break;
            case 'g':
            case 'G':
            case 'V': {
                // ISO 8601: the week runs Monday to Sunday, and a week
                // belongs to the year that holds its Thursday.
                const int monday_based = (weekday + 6) % 7; // 0 = Monday
                int week = (tm->tm_yday - monday_based + 10) / 7;
                int64_t iso_year = year;
                if (week < 1) {
                    iso_year--;
                    week = iso_weeks_in_year(iso_year);
                } else if (week == 53 && iso_weeks_in_year(iso_year) == 52) {
                    iso_year++;
                    week = 1;
                }
                if (*f == 'V') {
                    put_number(&out, week, 2);
                } else if (*f == 'G') {
                    put_number(&out, (long)iso_year, 4);
                } else {
                    put_number(&out, (long)(iso_year % 100), 2);
                }
                break;
            }
            case 'H':
                put_number(&out, tm->tm_hour, 2);
                break;
            case 'I':
                put_number(&out, tm->tm_hour % 12 == 0 ? 12 : tm->tm_hour % 12, 2);
                break;
            case 'j':
                put_number(&out, tm->tm_yday + 1, 3);
                break;
            case 'k':
                put_space_number(&out, tm->tm_hour);
                break;
            case 'l':
                put_space_number(&out, tm->tm_hour % 12 == 0 ? 12 : tm->tm_hour % 12);
                break;
            case 'm':
                put_number(&out, tm->tm_mon + 1, 2);
                break;
            case 'M':
                put_number(&out, tm->tm_min, 2);
                break;
            case 'n':
                put(&out, "\n", 1);
                break;
            case 'p':
                puts_(&out, tm->tm_hour < 12 ? "AM" : "PM");
                break;
            case 'r':
                strftime(text, sizeof(text), "%I:%M:%S %p", tm);
                puts_(&out, text);
                break;
            case 'R':
                strftime(text, sizeof(text), "%H:%M", tm);
                puts_(&out, text);
                break;
            case 's': {
                const int64_t t = timeutil_epoch_from_civil(year, month + 1, tm->tm_mday, (unsigned)tm->tm_hour,
                                                            (unsigned)tm->tm_min, (unsigned)tm->tm_sec) -
                                  tm->tm_gmtoff;
                put_number(&out, (long)t, 0);
                break;
            }
            case 'S':
                put_number(&out, tm->tm_sec, 2);
                break;
            case 't':
                put(&out, "\t", 1);
                break;
            case 'T':
                strftime(text, sizeof(text), "%H:%M:%S", tm);
                puts_(&out, text);
                break;
            case 'u':
                put_number(&out, weekday == 0 ? 7 : weekday, 1);
                break;
            case 'U':
                put_number(&out, (tm->tm_yday + 7 - (int)weekday) / 7, 2);
                break;
            case 'w':
                put_number(&out, weekday, 1);
                break;
            case 'W':
                put_number(&out, (tm->tm_yday + 7 - ((int)weekday + 6) % 7) / 7, 2);
                break;
            case 'x':
                strftime(text, sizeof(text), "%m/%d/%y", tm);
                puts_(&out, text);
                break;
            case 'X':
                strftime(text, sizeof(text), "%H:%M:%S", tm);
                puts_(&out, text);
                break;
            case 'y':
                put_number(&out, (year % 100 + 100) % 100, 2);
                break;
            case 'Y':
                put_number(&out, year, 4);
                break;
            case 'z': {
                const long minutes = tm->tm_gmtoff < 0 ? -((-tm->tm_gmtoff) / 60) : tm->tm_gmtoff / 60;
                put(&out, minutes < 0 ? "-" : "+", 1);
                const long magnitude = minutes < 0 ? -minutes : minutes;
                put_number(&out, magnitude / 60, 2);
                put_number(&out, magnitude % 60, 2);
                break;
            }
            case 'Z':
                puts_(&out, tm->tm_zone ? tm->tm_zone : "");
                break;
            case '%':
                put(&out, "%", 1);
                break;
            case '\0':
                // A trailing percent is kept, and it ended the format.
                put(&out, "%", 1);
                f--;
                break;
            default:
                // An unknown conversion is copied as it was written.
                put(&out, "%", 1);
                put(&out, f, 1);
                break;
        }
    }
    if (out.overflow) {
        if (maxsize > 0)
            s[0] = '\0';
        return 0;
    }
    s[out.used] = '\0';
    return out.used;
}
