#include <kernel/time/wallclock.h>
#include <uapi/timeutil.h>

// SMP: offsets are read by SYS_GETTIME on every core and written by the NTP
// path (syscall context). Naturally aligned 64/32-bit atomics suffice; a
// RELEASE store pairs with the ACQUIRE load so a reader that sees the new
// offset also sees the synced flag published with it.

namespace {

int64_t g_utc_offset = 0;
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

void wallclock_set_utc_epoch(uint64_t epoch_seconds)
{
    const int64_t epoch = static_cast<int64_t>(epoch_seconds);
    if (epoch < kEpochMin || epoch >= kEpochMax)
        return;
    const int64_t offset = epoch - rtc_epoch_now();
    __atomic_store_n(&g_utc_offset, offset, __ATOMIC_RELEASE);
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

uint64_t wallclock_utc_epoch()
{
    const int64_t offset = __atomic_load_n(&g_utc_offset, __ATOMIC_ACQUIRE);
    const int64_t epoch = rtc_epoch_now() + offset;
    return static_cast<uint64_t>(epoch < kEpochMin ? kEpochMin : epoch);
}

bool wallclock_is_synced()
{
    return __atomic_load_n(&g_synced, __ATOMIC_ACQUIRE);
}

void wallclock_get_local(RTCTime *out)
{
    if (!out)
        return;
    RTCTime rtc;
    rtc_get_time(&rtc);
    const int64_t utc_offset = __atomic_load_n(&g_utc_offset, __ATOMIC_ACQUIRE);
    const int32_t tz_offset = __atomic_load_n(&g_tz_offset, __ATOMIC_ACQUIRE);
    wallclock_shift_rtc(&rtc, utc_offset + tz_offset, out);
}
