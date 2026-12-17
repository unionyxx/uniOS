#include "time.h"

#include <stdio.h>

#include "config_utils.h"
#include "stdlib.h"
#include "string.h"
#include "unistd.h"

int64_t time_epoch_from_sys(const struct SysTime *t)
{
    if (!t)
        return 0;
    return timeutil_epoch_from_civil(t->year, t->month, t->day, t->hour, t->minute, t->second);
}

void time_sys_from_epoch(int64_t epoch, struct SysTime *out)
{
    if (!out)
        return;
    int64_t y;
    unsigned mo, d, hh, mm, ss;
    timeutil_civil_from_epoch(epoch, &y, &mo, &d, &hh, &mm, &ss);
    if (y < 0)
        y = 0;
    if (y > 9999)
        y = 9999;
    out->year = (uint16_t)y;
    out->month = (uint8_t)mo;
    out->day = (uint8_t)d;
    out->hour = (uint8_t)hh;
    out->minute = (uint8_t)mm;
    out->second = (uint8_t)ss;
}

int time_tz_offset_minutes(int rule, int std_minutes, int64_t utc_epoch)
{
    const int32_t std_seconds = (int32_t)std_minutes * 60;
    return (std_seconds + timeutil_dst_offset_seconds(rule, std_seconds, utc_epoch)) / 60;
}

static const char *const tz_rule_names[] = {"none", "us", "eu", "au", "nz", "cl", "eg"};

int time_tz_rule_from_name(const char *name)
{
    if (name) {
        for (int i = 0; i < (int)(sizeof(tz_rule_names) / sizeof(tz_rule_names[0])); i++) {
            if (strcmp(name, tz_rule_names[i]) == 0)
                return i;
        }
    }
    return TIMEUTIL_TZ_NONE;
}

const char *time_tz_rule_name(int rule)
{
    if (rule < 0 || rule >= (int)(sizeof(tz_rule_names) / sizeof(tz_rule_names[0])))
        return "none";
    return tz_rule_names[rule];
}

int time_apply_config_timezone(const char *config)
{
    if (!config)
        return -1;
    char value[32];
    if (!cfg_line_value(config, "tz_std_offset", value, sizeof(value)))
        return -1;
    const int std_minutes = atoi(value);
    if (std_minutes < -14 * 60 || std_minutes > 14 * 60)
        return -1;
    char rule_name[16] = "none";
    cfg_line_value(config, "tz_rule", rule_name, sizeof(rule_name));
    const int rule = time_tz_rule_from_name(rule_name);
    const int offset = time_tz_offset_minutes(rule, std_minutes, (int64_t)get_utc_epoch());
    if (set_timezone(offset) != 0)
        return -1;
    return offset;
}

void time_format_utc_offset(char *out, size_t out_size, int offset_minutes)
{
    if (!out || out_size == 0)
        return;
    if (offset_minutes == 0) {
        snprintf(out, out_size, "UTC");
        return;
    }
    const int abs_minutes = offset_minutes < 0 ? -offset_minutes : offset_minutes;
    snprintf(out, out_size, "UTC%c%02d:%02d", offset_minutes < 0 ? '-' : '+', abs_minutes / 60, abs_minutes % 60);
}
