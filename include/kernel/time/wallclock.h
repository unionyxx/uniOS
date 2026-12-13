#pragma once
#include <drivers/rtc/rtc.h>
#include <stdint.h>

// Wall-clock policy on top of the CMOS RTC. The kernel keeps two offsets:
//   utc_offset: NTP discipline, UTC = RTC + utc_offset (SYS_SET_TIME)
//   tz_offset:  display zone, local = UTC + tz_offset (SYS_SET_TIMEZONE)
// SYS_GETTIME returns local time through wallclock_get_local, so every
// existing clock consumer (menubar, Clock, Calendar, dock, shell date) shows
// the configured zone without changes. The RTC hardware is never written.

// Discipline the wall clock to a UTC epoch (NTP). The offset is computed
// against the RTC at call time; the epoch must be within 2000..2100.
void wallclock_set_utc_epoch(uint64_t epoch_seconds);
void wallclock_set_tz_offset(int32_t offset_seconds);
int32_t wallclock_tz_offset_seconds();
// Current UTC epoch (RTC + NTP offset, no display zone).
uint64_t wallclock_utc_epoch();
bool wallclock_is_synced();
// RTC + NTP offset + display zone, weekday recomputed.
void wallclock_get_local(RTCTime *out);

// Pure offset application over a civil time (no hardware access, ktest-covered).
void wallclock_shift_rtc(const RTCTime *in, int64_t offset_seconds, RTCTime *out);
