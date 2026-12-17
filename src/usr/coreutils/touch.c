#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-acm] [-r reference] [-t time] file ...";

typedef struct
{
    bool access_time;
    bool modify_time;
    bool no_create;
    bool have_reference;
    bool have_time;
    struct timespec atime;
    struct timespec mtime;
} TouchOptions;

static int two_digits(const char *text)
{
    if (text[0] < '0' || text[0] > '9' || text[1] < '0' || text[1] > '9')
        return -1;
    return (text[0] - '0') * 10 + text[1] - '0';
}

static bool parse_timestamp(const char *text, time_t *out)
{
    const char *dot = strchr(text, '.');
    const size_t length = dot ? (size_t)(dot - text) : strlen(text);
    if ((length != 8 && length != 10 && length != 12) ||
        (dot && (dot[1] < '0' || dot[1] > '9' || dot[2] < '0' || dot[2] > '9' || dot[3] != '\0')))
        return false;
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9')
            return false;
    }

    int year;
    size_t offset;
    if (length == 12) {
        const int century = two_digits(text);
        const int part = two_digits(text + 2);
        year = century * 100 + part;
        offset = 4;
    } else {
        const int part = two_digits(text);
        year = length == 10 ? (part >= 69 ? 1900 + part : 2000 + part) : 2000;
        offset = length == 10 ? 2 : 0;
    }
    const int month = two_digits(text + offset);
    const int day = two_digits(text + offset + 2);
    const int hour = two_digits(text + offset + 4);
    const int minute = two_digits(text + offset + 6);
    const int second = dot ? two_digits(dot + 1) : 0;
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second < 0 || second > 60)
        return false;

    struct tm broken = {.tm_year = year - 1900,
                        .tm_mon = month - 1,
                        .tm_mday = day,
                        .tm_hour = hour,
                        .tm_min = minute,
                        .tm_sec = second,
                        .tm_isdst = -1};
    const time_t converted = mktime(&broken);
    if (converted == (time_t)-1 || broken.tm_year != year - 1900 || broken.tm_mon != month - 1 ||
        broken.tm_mday != day || broken.tm_hour != hour || broken.tm_min != minute || broken.tm_sec != second)
        return false;
    *out = converted;
    return true;
}

static bool touch_file(const char *path, const TouchOptions *options)
{
    struct stat info;
    if (!options->no_create && stat(path, &info) != 0 && errno == ENOENT) {
        const int fd = open(path, O_WRONLY | O_CREAT, 0666);
        if (fd < 0) {
            cu_fail(path);
            return false;
        }
        if (close(fd) != 0) {
            cu_fail(path);
            return false;
        }
    }

    struct timespec times[2] = {{0, options->access_time ? UTIME_NOW : UTIME_OMIT},
                                {0, options->modify_time ? UTIME_NOW : UTIME_OMIT}};
    if (options->have_reference || options->have_time) {
        if (options->access_time)
            times[0] = options->atime;
        if (options->modify_time)
            times[1] = options->mtime;
    }
    if (utimensat(AT_FDCWD, path, times, 0) == 0)
        return true;
    cu_fail(path);
    return false;
}

COREUTIL_COMMAND(touch)
{
    TouchOptions options = {.access_time = true, .modify_time = true};
    bool selected = false;
    int option;
    while ((option = cu_getopt(argc, argv, "acmr:t:", synopsis)) != -1) {
        if ((option == 'a' || option == 'm') && !selected) {
            options.access_time = options.modify_time = false;
            selected = true;
        }
        if (option == 'a')
            options.access_time = true;
        else if (option == 'm')
            options.modify_time = true;
        else if (option == 'c')
            options.no_create = true;
        else if (option == 'r') {
            struct stat reference;
            if (stat(optarg, &reference) != 0) {
                cu_fail(optarg);
                return 1;
            }
            options.have_reference = true;
            options.atime = reference.st_atim;
            options.mtime = reference.st_mtim;
        } else {
            options.have_time = true;
            if (!parse_timestamp(optarg, &options.atime.tv_sec)) {
                cu_error("invalid date format: %s", optarg);
                return 2;
            }
            options.atime.tv_nsec = 0;
            options.mtime = options.atime;
        }
    }
    if (options.have_reference && options.have_time) {
        cu_error("-r and -t are mutually exclusive");
        return 2;
    }
    if (optind == argc)
        cu_usage(synopsis);

    int status = 0;
    for (int i = optind; i < argc; i++) {
        if (!touch_file(argv[i], &options))
            status = 1;
    }
    return status;
}
