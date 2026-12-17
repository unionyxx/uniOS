#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "duration ...";

// A duration in seconds: a non-negative number with an optional s, m, h or
// d suffix.
static bool parse_duration(const char *text, double *seconds)
{
    size_t length = strlen(text);
    double scale = 1.0;
    switch (length > 0 ? text[length - 1] : '\0') {
        case 's':
            scale = 1.0;
            length--;
            break;
        case 'm':
            scale = 60.0;
            length--;
            break;
        case 'h':
            scale = 3600.0;
            length--;
            break;
        case 'd':
            scale = 86400.0;
            length--;
            break;
        default:
            break;
    }
    char number[32];
    if (length == 0 || length >= sizeof(number))
        return false;
    memcpy(number, text, length);
    number[length] = '\0';
    double value;
    if (!cu_parse_double(number, &value) || value < 0.0)
        return false;
    *seconds = value * scale;
    return true;
}

COREUTIL_COMMAND(sleep)
{
    if (optind == argc)
        cu_usage(synopsis);
    double total = 0.0;
    for (int i = optind; i < argc; i++) {
        double seconds;
        if (!parse_duration(argv[i], &seconds))
            cu_bad_number("time interval", argv[i]);
        total += seconds;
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
