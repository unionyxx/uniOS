#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-u] [+format]";

COREUTIL_COMMAND(date)
{
    bool utc = false;
    int option;
    while ((option = cu_getopt(argc, argv, "u", synopsis)) != -1) {
        utc = true;
        (void)option;
    }
    if (optind + 1 < argc || (optind < argc && argv[optind][0] != '+'))
        cu_usage(synopsis);

    const time_t now = time(NULL);
    if (now == (time_t)-1) {
        cu_fail("time");
        return 1;
    }
    struct tm broken;
    if (utc) {
        if (!gmtime_r(&now, &broken)) {
            cu_fail("gmtime");
            return 1;
        }
    } else if (!localtime_r(&now, &broken)) {
        cu_fail("localtime");
        return 1;
    }

    const char *format = optind < argc ? argv[optind] + 1 : "%a %b %e %T %Z %Y";
    char text[4096];
    const size_t length = strftime(text, sizeof(text) - 1, format, &broken);
    if (length == 0 && format[0] != '\0') {
        cu_error("formatted date is too long");
        return 1;
    }
    text[length] = '\n';
    if (cu_write_all(STDOUT_FILENO, text, length + 1) != CU_COPY_OK) {
        cu_fail("stdout");
        return 1;
    }
    return 0;
}
