#include <kernel/ktest.h>
#include <kernel/time/wallclock.h>
#include <uapi/timeutil.h>

// Pure-math coverage for the wall clock: epoch conversion, weekday, DST rule
// transitions and the RTC offset application. Transition dates below are
// hand-computed for 2026 (US Mar 8 / Nov 1, EU Mar 29 / Oct 25, AU Oct 4 /
// Apr 5, NZ Sep 27 / Apr 5, CL Sep 6 / Apr 5, EG Apr 24 / Oct 30).

KTEST(wallclock_epoch_known_values)
{
    KTEST_EXPECT_EQ(timeutil_epoch_from_civil(1970, 1, 1, 0, 0, 0), 0);
    KTEST_EXPECT_EQ(timeutil_epoch_from_civil(2000, 1, 1, 0, 0, 0), 946684800);
    KTEST_EXPECT_EQ(timeutil_epoch_from_civil(2024, 2, 29, 0, 0, 0), 1709164800);
    KTEST_EXPECT_EQ(timeutil_epoch_from_civil(2025, 1, 1, 0, 0, 0), 1735689600);
    KTEST_EXPECT_EQ(timeutil_epoch_from_civil(2026, 1, 1, 0, 0, 0), 1767225600);
    KTEST_EXPECT_EQ(timeutil_epoch_from_civil(2026, 12, 14, 0, 0, 0), 1797206400);
    KTEST_EXPECT_EQ(timeutil_days_from_civil(2000, 1, 1), 10957);
}

KTEST(wallclock_epoch_roundtrip)
{
    const int64_t epochs[] = {0, 946684800, 1709164800, 1767225600, 1797206400, 1797206400 + 45296, 4102444799};
    for (int64_t e : epochs) {
        int64_t y;
        unsigned mo, d, hh, mm, ss;
        timeutil_civil_from_epoch(e, &y, &mo, &d, &hh, &mm, &ss);
        KTEST_EXPECT_EQ(timeutil_epoch_from_civil(y, mo, d, hh, mm, ss), e);
    }
    // Negative epochs (pre-1970) must floor toward the previous day.
    int64_t y;
    unsigned mo, d, hh, mm, ss;
    timeutil_civil_from_epoch(-1, &y, &mo, &d, &hh, &mm, &ss);
    KTEST_EXPECT_EQ(y, 1969);
    KTEST_EXPECT_EQ(mo, 12u);
    KTEST_EXPECT_EQ(d, 31u);
    KTEST_EXPECT_EQ(hh, 23u);
    KTEST_EXPECT_EQ(mm, 59u);
    KTEST_EXPECT_EQ(ss, 59u);
}

KTEST(wallclock_weekday)
{
    KTEST_EXPECT_EQ(timeutil_weekday(1970, 1, 1), 4u);   // Thursday
    KTEST_EXPECT_EQ(timeutil_weekday(2000, 1, 1), 6u);   // Saturday
    KTEST_EXPECT_EQ(timeutil_weekday(2026, 12, 14), 1u); // Monday
    KTEST_EXPECT_EQ(timeutil_weekday(2026, 3, 8), 0u);   // Sunday
}

KTEST(wallclock_nth_weekday)
{
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 3, 0, 2), 8u);   // 2nd Sun Mar (US start)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 11, 0, 1), 1u);  // 1st Sun Nov (US end)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 3, 0, 0), 29u);  // last Sun Mar (EU start)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 10, 0, 0), 25u); // last Sun Oct (EU end)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 10, 0, 1), 4u);  // 1st Sun Oct (AU start)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 4, 0, 1), 5u);   // 1st Sun Apr (AU/NZ/CL end)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 9, 0, 0), 27u);  // last Sun Sep (NZ start)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 9, 0, 1), 6u);   // 1st Sun Sep (CL start)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 4, 5, 0), 24u);  // last Fri Apr (EG start)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 10, 5, 0), 30u); // last Fri Oct (EG end)
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2026, 2, 0, 5), 0u);   // no 5th Sunday Feb 2026
    KTEST_EXPECT_EQ(timeutil_nth_weekday(2024, 2, 0, 0), 25u);  // leap Feb last Sunday
}

KTEST(wallclock_dst_us)
{
    const int32_t est = -5 * 3600;
    // 2026: DST Mar 8 02:00 std (07:00 UTC) -> Nov 1 02:00 dst (06:00 UTC).
    const int64_t start = timeutil_epoch_from_civil(2026, 3, 8, 7, 0, 0);
    const int64_t end = timeutil_epoch_from_civil(2026, 11, 1, 6, 0, 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_US, est, start - 1), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_US, est, start), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_US, est, end - 1), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_US, est, end), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_US, est, timeutil_epoch_from_civil(2026, 7, 15, 12, 0, 0)),
                    3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_US, est, timeutil_epoch_from_civil(2026, 1, 15, 12, 0, 0)),
                    0);
    // Phoenix: fixed offset, no DST ever.
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_NONE, -7 * 3600, start), 0);
}

KTEST(wallclock_dst_eu)
{
    const int32_t cet = 3600;
    // 2026: Mar 29 01:00 UTC -> Oct 25 01:00 UTC, independent of std offset.
    const int64_t start = timeutil_epoch_from_civil(2026, 3, 29, 1, 0, 0);
    const int64_t end = timeutil_epoch_from_civil(2026, 10, 25, 1, 0, 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EU, cet, start - 1), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EU, cet, start), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EU, cet, end - 1), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EU, cet, end), 0);
    // Azores (std -1h) transitions at the same UTC instant.
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EU, -3600, start), 3600);
}

KTEST(wallclock_dst_au)
{
    const int32_t aest = 10 * 3600;
    // 2026: Oct 4 02:00 std (Oct 3 16:00 UTC) -> Apr 5 03:00 dst (Apr 4 16:00 UTC).
    const int64_t start = timeutil_epoch_from_civil(2026, 10, 3, 16, 0, 0);
    const int64_t end = timeutil_epoch_from_civil(2026, 4, 4, 16, 0, 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, aest, start - 1), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, aest, start), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, aest, end - 1), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, aest, end), 0);
    // Southern wrap: January and December are DST, July is not.
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, aest, timeutil_epoch_from_civil(2026, 1, 15, 0, 0, 0)),
                    3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, aest, timeutil_epoch_from_civil(2026, 12, 15, 0, 0, 0)),
                    3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, aest, timeutil_epoch_from_civil(2026, 7, 15, 0, 0, 0)),
                    0);
    // Adelaide half-hour standard offset uses the same rule but transitions
    // 30 minutes later than Sydney (02:00 local std = Oct 3 16:30 UTC).
    const int32_t acst = 9 * 3600 + 1800;
    const int64_t adl_start = timeutil_epoch_from_civil(2026, 10, 3, 16, 30, 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, acst, start), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, acst, adl_start - 1), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_AU, acst, adl_start), 3600);
}

KTEST(wallclock_dst_nz_cl_eg)
{
    // NZ 2026: Sep 27 02:00 std (Sep 26 14:00 UTC) -> Apr 5 03:00 dst (Apr 4 14:00 UTC).
    const int64_t nz_start = timeutil_epoch_from_civil(2026, 9, 26, 14, 0, 0);
    const int64_t nz_end = timeutil_epoch_from_civil(2026, 4, 4, 14, 0, 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_NZ, 12 * 3600, nz_start - 1), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_NZ, 12 * 3600, nz_start), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_NZ, 12 * 3600, nz_end), 0);
    KTEST_EXPECT_EQ(
        timeutil_dst_offset_seconds(TIMEUTIL_TZ_NZ, 12 * 3600, timeutil_epoch_from_civil(2026, 2, 1, 0, 0, 0)), 3600);

    // CL 2026: Sep 6 00:00 std (04:00 UTC) -> Apr 5 00:00 dst (03:00 UTC).
    const int64_t cl_start = timeutil_epoch_from_civil(2026, 9, 6, 4, 0, 0);
    const int64_t cl_end = timeutil_epoch_from_civil(2026, 4, 5, 3, 0, 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_CL, -4 * 3600, cl_start - 1), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_CL, -4 * 3600, cl_start), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_CL, -4 * 3600, cl_end), 0);

    // EG 2026: last Fri Apr 24 00:00 std (Apr 23 22:00 UTC) -> last Fri Oct 30
    // 00:00 dst (Oct 29 21:00 UTC).
    const int64_t eg_start = timeutil_epoch_from_civil(2026, 4, 23, 22, 0, 0);
    const int64_t eg_end = timeutil_epoch_from_civil(2026, 10, 29, 21, 0, 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EG, 2 * 3600, eg_start - 1), 0);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EG, 2 * 3600, eg_start), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EG, 2 * 3600, eg_end - 1), 3600);
    KTEST_EXPECT_EQ(timeutil_dst_offset_seconds(TIMEUTIL_TZ_EG, 2 * 3600, eg_end), 0);
}

KTEST(wallclock_shift_boundaries)
{
    RTCTime in = {};
    RTCTime out = {};

    // Year rollover forward.
    in.year = 2026;
    in.month = 12;
    in.day = 31;
    in.hour = 23;
    in.minute = 30;
    in.second = 0;
    wallclock_shift_rtc(&in, 3600, &out);
    KTEST_EXPECT_EQ(out.year, 2027);
    KTEST_EXPECT_EQ(out.month, 1);
    KTEST_EXPECT_EQ(out.day, 1);
    KTEST_EXPECT_EQ(out.hour, 0);
    KTEST_EXPECT_EQ(out.minute, 30);
    KTEST_EXPECT_EQ(out.weekday, 5); // 2027-01-01 is a Friday

    // Month rollover backward (non-leap February).
    in.year = 2026;
    in.month = 3;
    in.day = 1;
    in.hour = 0;
    in.minute = 30;
    in.second = 0;
    wallclock_shift_rtc(&in, -3600, &out);
    KTEST_EXPECT_EQ(out.month, 2);
    KTEST_EXPECT_EQ(out.day, 28);
    KTEST_EXPECT_EQ(out.hour, 23);

    // Leap day.
    in.year = 2024;
    in.month = 2;
    in.day = 28;
    in.hour = 23;
    in.minute = 0;
    in.second = 0;
    wallclock_shift_rtc(&in, 7200, &out);
    KTEST_EXPECT_EQ(out.month, 2);
    KTEST_EXPECT_EQ(out.day, 29);
    KTEST_EXPECT_EQ(out.hour, 1);

    // Backward across the year boundary.
    in.year = 2026;
    in.month = 1;
    in.day = 1;
    in.hour = 0;
    in.minute = 30;
    in.second = 0;
    wallclock_shift_rtc(&in, -3600, &out);
    KTEST_EXPECT_EQ(out.year, 2025);
    KTEST_EXPECT_EQ(out.month, 12);
    KTEST_EXPECT_EQ(out.day, 31);
    KTEST_EXPECT_EQ(out.hour, 23);

    // Out-of-range epochs clamp instead of wrapping the calendar.
    in.year = 2000;
    in.month = 1;
    in.day = 1;
    in.hour = 0;
    in.minute = 0;
    in.second = 0;
    wallclock_shift_rtc(&in, -1, &out);
    KTEST_EXPECT_EQ(out.year, 2000);
    KTEST_EXPECT_EQ(out.month, 1);
    KTEST_EXPECT_EQ(out.day, 1);
    in.year = 2099;
    in.month = 12;
    in.day = 31;
    in.hour = 23;
    in.minute = 59;
    in.second = 59;
    wallclock_shift_rtc(&in, 3600, &out);
    KTEST_EXPECT_EQ(out.year, 2099);
    KTEST_EXPECT_EQ(out.month, 12);
    KTEST_EXPECT_EQ(out.day, 31);
}
