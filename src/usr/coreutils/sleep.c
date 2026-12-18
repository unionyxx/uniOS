#include <errno.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "duration ...";

// A duration in seconds: a non-negative finite number with an optional s, m,
// h or d suffix. The exclusive limit is 2^63, one past time_t's largest value.
static bool parse_duration(const char *text, double *seconds)
{
    errno = 0;
    char *end;
    const double value = strtod(text, &end);
    if (end == text || errno == ERANGE || !__builtin_isfinite(value) || value < 0.0)
        return false;

    double scale = 1.0;
    if (*end != '\0') {
        if (end[1] != '\0')
            return false;
        switch (*end) {
            case 's':
                break;
            case 'm':
                scale = 60.0;
                break;
            case 'h':
                scale = 3600.0;
                break;
            case 'd':
                scale = 86400.0;
                break;
            default:
                return false;
        }
    }
    const double scaled = value * scale;
    if (!__builtin_isfinite(scaled) || scaled >= 0x1p63)
        return false;
    *seconds = scaled;
    return true;
}

COREUTIL_COMMAND(sleep)
{
    while (cu_getopt(argc, argv, "", synopsis) != -1) {
    }
    if (optind == argc)
        cu_usage(synopsis);
    double total = 0.0;
    for (int i = optind; i < argc; i++) {
        double seconds;
        if (!parse_duration(argv[i], &seconds))
            cu_bad_number("time interval", argv[i]);
        total += seconds;
        if (!__builtin_isfinite(total) || total >= 0x1p63)
            cu_bad_number("time interval", argv[i]);
    }

    struct timespec remaining;
    remaining.tv_sec = (time_t)total;
    remaining.tv_nsec = (long)((total - (double)remaining.tv_sec) * 1e9);
    // A signal with a handler cuts the wait short only by the time left.
    while (nanosleep(&remaining, &remaining) != 0) {
        if (errno == EINTR)
            continue;
        cu_fail("nanosleep");
        return 1;
    }
    return 0;
}
