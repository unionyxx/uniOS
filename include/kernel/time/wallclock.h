#pragma once
#include <drivers/rtc/rtc.h>
#include <stdint.h>

// Wall clock on top of the CMOS RTC. The RTC is sampled once at boot into a
// software clock (epoch plus the monotonic timebase), so reads are cheap.
// The kernel keeps two offsets on top of it:
//   NTP discipline: re-samples the epoch (SYS_SET_TIME)
//   tz_offset: display zone, local = UTC + tz_offset (SYS_SET_TIMEZONE)
// SYS_GETTIME returns local time through wallclock_get_local, so every
// existing clock consumer (menubar, Clock, Calendar, dock, shell date) shows
// the configured zone without changes. The RTC hardware is never written.

// Sample the RTC into the software clock. Call once, after the RTC driver
// and the monotonic timebase are up.
void wallclock_init();

// Discipline the wall clock to a UTC epoch (NTP); the epoch must be within
// 2000..2100.
void wallclock_set_utc_epoch(uint64_t epoch_seconds);
void wallclock_set_tz_offset(int32_t offset_seconds);
int32_t wallclock_tz_offset_seconds();
// Current UTC epoch (software clock, no display zone).
uint64_t wallclock_utc_epoch();
uint64_t wallclock_utc_ns();
bool wallclock_is_synced();
// UTC epoch + display zone as civil time, weekday recomputed.
void wallclock_get_local(RTCTime *out);

// Pure offset application over a civil time (no hardware access, ktest-covered).
void wallclock_shift_rtc(const RTCTime *in, int64_t offset_seconds, RTCTime *out);
