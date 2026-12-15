#include <drivers/rtc/rtc.h>
#include <kernel/sync/spinlock.h>
#include <kernel/time/timekeeping.h>
#include <kernel/time/wallclock.h>
#include <uapi/timeutil.h>

// Wall-clock policy on top of the CMOS RTC. The RTC is read exactly once, at
// boot; from then on the clock is a software clock (an epoch sampled against
// the monotonic timebase), so reading it costs no hardware access. The
// kernel keeps two offsets on top of it:
//   utc_offset: NTP discipline, applied by re-sampling the epoch (SYS_SET_TIME)
//   tz_offset:  display zone, local = UTC + tz_offset (SYS_SET_TIMEZONE)
// SYS_GETTIME returns local time through wallclock_get_local, so every
// existing clock consumer (menubar, Clock, Calendar, dock, shell date) shows
// the configured zone without changes. The RTC hardware is never written.

namespace {

Spinlock g_wallclock_lock = SPINLOCK_INIT; // guards the sampled epoch pair
int64_t g_utc_epoch = 0;                   // UTC epoch sampled at g_base_mono_ns
uint64_t g_base_mono_ns = 0;
bool g_initialized = false;

int32_t g_tz_offset = 0;
bool g_synced = false;

// Keep reported years inside the uint16 RTCTime field and reject nonsense
// epochs (a bogus NTP reply must not wrap the calendar into the stone age).
constexpr int64_t kEpochMin = 946684800;  // 2000-01-01T00:00:00Z
constexpr int64_t kEpochMax = 4102444800; // 2100-01-01T00:00:00Z

int64_t rtc_epoch_now()
{
    RTCTime rtc;
    rtc_get_time(&rtc);
    return timeutil_epoch_from_civil(rtc.year, rtc.month, rtc.day, rtc.hour, rtc.minute, rtc.second);
}

} // namespace

void wallclock_shift_rtc(const RTCTime *in, int64_t offset_seconds, RTCTime *out)
{
    int64_t epoch =
        timeutil_epoch_from_civil(in->year, in->month, in->day, in->hour, in->minute, in->second) + offset_seconds;
    if (epoch < kEpochMin)
        epoch = kEpochMin;
    if (epoch >= kEpochMax)
        epoch = kEpochMax - 1;

    int64_t y;
    unsigned mo, d, hh, mm, ss;
    timeutil_civil_from_epoch(epoch, &y, &mo, &d, &hh, &mm, &ss);
    out->year = static_cast<uint16_t>(y);
    out->month = static_cast<uint8_t>(mo);
    out->day = static_cast<uint8_t>(d);
    out->hour = static_cast<uint8_t>(hh);
    out->minute = static_cast<uint8_t>(mm);
    out->second = static_cast<uint8_t>(ss);
    out->weekday = static_cast<uint8_t>(timeutil_weekday(y, mo, d));
}

// Samples the RTC into the software clock. Call once the RTC driver and the
// monotonic timebase are up; before it runs the clock reports kEpochMin.
void wallclock_init()
{
    const int64_t rtc_epoch = rtc_epoch_now();
    const uint64_t now = timekeeping_monotonic_ns();

    uint64_t flags = spinlock_acquire_irqsave(&g_wallclock_lock);
    g_utc_epoch = rtc_epoch < kEpochMin ? kEpochMin : rtc_epoch;
    g_base_mono_ns = now;
    g_initialized = true;
    spinlock_release_irqrestore(&g_wallclock_lock, flags);
}

void wallclock_set_utc_epoch(uint64_t epoch_seconds)
{
    if (epoch_seconds < static_cast<uint64_t>(kEpochMin) || epoch_seconds >= static_cast<uint64_t>(kEpochMax))
        return;
    const uint64_t now = timekeeping_monotonic_ns();

    uint64_t flags = spinlock_acquire_irqsave(&g_wallclock_lock);
    g_utc_epoch = static_cast<int64_t>(epoch_seconds);
    g_base_mono_ns = now;
    spinlock_release_irqrestore(&g_wallclock_lock, flags);

    __atomic_store_n(&g_synced, true, __ATOMIC_RELEASE);
}

void wallclock_set_tz_offset(int32_t offset_seconds)
{
    __atomic_store_n(&g_tz_offset, offset_seconds, __ATOMIC_RELEASE);
}

int32_t wallclock_tz_offset_seconds()
{
    return __atomic_load_n(&g_tz_offset, __ATOMIC_ACQUIRE);
}

uint64_t wallclock_utc_ns()
{
    const uint64_t now = timekeeping_monotonic_ns();

    uint64_t flags = spinlock_acquire_irqsave(&g_wallclock_lock);
    const int64_t epoch = g_utc_epoch;
    const uint64_t base = g_base_mono_ns;
    const bool initialized = g_initialized;
    spinlock_release_irqrestore(&g_wallclock_lock, flags);

    if (!initialized)
        return static_cast<uint64_t>(kEpochMin) * 1000000000ULL;
    // The monotonic source can take a tiny backwards step on a CPU
    // migration; clamp instead of wrapping into the far future.
    const uint64_t elapsed = now > base ? now - base : 0;
    const uint64_t utc = static_cast<uint64_t>(epoch) * 1000000000ULL + elapsed;
    return utc < static_cast<uint64_t>(kEpochMin) * 1000000000ULL ? static_cast<uint64_t>(kEpochMin) * 1000000000ULL
                                                                  : utc;
}

uint64_t wallclock_utc_epoch()
{
    return wallclock_utc_ns() / 1000000000ULL;
}

bool wallclock_is_synced()
{
    return __atomic_load_n(&g_synced, __ATOMIC_ACQUIRE);
}

void wallclock_get_local(RTCTime *out)
{
    if (!out)
        return;
    int64_t epoch = static_cast<int64_t>(wallclock_utc_epoch()) +
                    static_cast<int64_t>(__atomic_load_n(&g_tz_offset, __ATOMIC_ACQUIRE));
    if (epoch < kEpochMin)
        epoch = kEpochMin;
    if (epoch >= kEpochMax)
        epoch = kEpochMax - 1;

    int64_t y;
    unsigned mo, d, hh, mm, ss;
    timeutil_civil_from_epoch(epoch, &y, &mo, &d, &hh, &mm, &ss);
    out->year = static_cast<uint16_t>(y);
    out->month = static_cast<uint8_t>(mo);
    out->day = static_cast<uint8_t>(d);
    out->hour = static_cast<uint8_t>(hh);
    out->minute = static_cast<uint8_t>(mm);
    out->second = static_cast<uint8_t>(ss);
    out->weekday = static_cast<uint8_t>(timeutil_weekday(y, mo, d));
}
