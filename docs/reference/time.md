# Time and Timezones

The wall clock is the CMOS RTC plus two kernel-held offsets (`src/kernel/time/wallclock.cpp`):

```
UTC   = RTC + utc_offset     (NTP discipline, SYS_SET_TIME)
local = UTC + tz_offset      (display zone, SYS_SET_TIMEZONE)
```

`SYS_GETTIME` (201) returns **local** time, so every clock consumer — menubar, Clock, Calendar, the dock's calendar icon, Settings readouts, shell `date` — shows the configured zone without per-app changes. `SYS_GET_UTC_EPOCH` (301) returns UTC without the display zone. The RTC hardware is never written; a bogus or absent RTC is corrected by NTP instead. Offsets are atomics, safe to read from any core. Epoch math and DST rules are shared integer code in `include/uapi/timeutil.h` (Hinnant civil-date algorithms), ktest-covered in `src/kernel/time/wallclock_tests.cpp`.

## POSIX clocks and sleeps

`clock_gettime(CLOCK_REALTIME)` reads the same epoch-plus-monotonic wall clock in nanoseconds (`wallclock_utc_ns`), without the display zone. `CLOCK_MONOTONIC`, `CLOCK_MONOTONIC_RAW`, and `CLOCK_BOOTTIME` read `timekeeping_monotonic_ns`; the coarse ids currently return the same precision. `gettimeofday` returns UTC seconds and microseconds, and zeroes the obsolete timezone output.

`nanosleep` rounds each remaining interval up to the scheduler's millisecond sleep. A deliverable signal that arrives before the requested duration returns `EINTR` and fills `rem` from the monotonic clock; `nanosleep` and `pause` are never restarted by `SA_RESTART`. `pause` sleeps in bounded slices until a deliverable signal is pending and otherwise has no timeout. libc also provides `sleep`, `usleep`, `clock_getres` (millisecond resolution), and `clock_nanosleep`, including absolute deadlines with `TIMER_ABSTIME`. These clocks and timers live in `time_clock.c`; uniOS `SysTime`/system-zone helpers are in `time_unios.c`.

## Broken-down time in libc

libc converts between `time_t` and calendar fields: `time`, `gmtime_r`, `localtime_r`, `mktime`, `timegm`, `asctime`, `ctime`, `difftime` and `strftime` (`src/usr/libc/time_calendar.c`). The arithmetic is the civil-time code shared with the kernel in `uapi/timeutil.h`. Out-of-range fields normalize, and `mktime` resolves a local time through the zone's standard and daylight offsets, using the caller's `tm_isdst` to choose inside the overlapping hour.

`tzset` chooses the zone. With `TZ` set it parses the POSIX form: a standard name and optional offset, an optional daylight name, and optional transition rules in the `Mmonth.week.weekday`, `Jn` or `n` forms with an optional `/time`. A daylight name without rules means the US rules, a bare name means UTC, and anything invalid falls back to UTC. Offsets follow POSIX and are the time added to local time to get UTC, so `EST5` is five hours west. Without `TZ` the zone comes from the system's `tz_rule`, `tz_std_offset` and `tz_city` settings (see [Runtime configuration](config.md)), the same settings that drive the kernel's display zone. `timezone`, `daylight` and `tzname` describe the chosen zone.

The zone is process-wide state. `tzset` caches the selected zone but invalidates that cache when `TZ` changes or transitions between set, empty, and unset; `localtime_r` and `mktime` perform that check on each call. Names are English, `struct tm` carries `tm_gmtoff` and `tm_zone`, and the functions without `_r` share one buffer.

## NTP sync

The SNTP client lives in libc (`src/usr/libc/ntp.c`): resolve the server, send a 48-byte mode-3 request to UDP/123, and validate the reply (matching source IP/port, server mode, stratum 1-15, and an originate timestamp that echoes the per-attempt nonce). Stale or unrelated packets are drained only until the current attempt's deadline. The accepted transmit timestamp is adjusted by half the measured round-trip time. Three attempts, two seconds each. `ntp_sync` feeds the result to `SYS_SET_TIME`, which accepts epochs in 2000..2100 only.

Two consumers share the client:

- **`/bin/timesync.elf`** — headless daemon (crt0 + libc, no GUI stack), spawned by init once the desktop is up. One maintenance cycle per minute: re-apply the configured zone (tracks DST flips and Settings edits) and sync when NTP is enabled and due (immediately at startup, then hourly). It sleeps in 1-second slices and wakes early when Settings bumps `time_sync_request_generation`, so the toggle takes effect within a second. Failures are silent and retried next cycle; a NIC-less boot idles. After a successful sync it publishes `time_last_sync_epoch` + `time_sync_generation` through `gui_time_sync_publish` (`uapi/gui.h`).
- **Settings > Date & Time** — the "Sync Now" button runs the exchange in-process (like the DHCP renew button) and reports the result in the status line.

The kernel net self-test has an NTP leg too: against slirp it queries the host responder `tools/smoke_net.py` runs on `127.0.0.1:8123` and disciplines the wall clock through the same `wallclock_set_utc_epoch` path. See [Testing](testing.md).

## Timezones and the closest-city picker

Settings > Date & Time offers a macOS-style closest-city search. The database is `rootfs/usr/share/zoneinfo/cities.txt` (staged to `/usr/share/zoneinfo/cities.txt`), one city per line:

```
City|Country|standard UTC offset in minutes|DST rule
Berlin|Germany|60|eu
```

Rules (`timeutil.h`): `none` (fixed), `us` (2nd Sun Mar 02:00 std → 1st Sun Nov 02:00 dst), `eu` (last Sun Mar → last Sun Oct, 01:00 UTC), `au` (1st Sun Oct → 1st Sun Apr), `nz` (last Sun Sep → 1st Sun Apr), `cl` (1st Sun Sep → 1st Sun Apr, Chile), `eg` (last Fri Apr → last Fri Oct, Egypt). Southern rules wrap the year. Transitions are evaluated exactly at the UTC instant. Offsets track current law (2026): zones that abolished DST use `none` with their permanent offset; Israel/Lebanon approximate `eu`, Cuba/Haiti/Bahamas approximate `us`, Morocco stays +1 outside Ramadan.

Selecting a city computes the DST-correct offset for the current UTC instant, applies it with `SYS_SET_TIMEZONE`, and persists the zone to `SYSTEM.CFG` (`tz_city`, `tz_country`, `tz_std_offset`, `tz_rule`). The stored standard offset + rule (not a frozen offset) is what init and the daemon re-evaluate, so DST flips are tracked while the machine runs and across boots. With no zone configured the display offset is 0 (UTC).

## Consumers

- init applies the configured zone at boot before the first desktop frames.
- The timesync daemon re-applies it every minute and keeps UTC disciplined hourly when enabled.
- `date` prints local time; `date -u` prints UTC.
- The Clock app's RTC phase servo sees local time through `SYS_GETTIME`; a genuine wall-clock step (NTP correction > 2 s) produces its single visible jump, small corrections stay smooth.
