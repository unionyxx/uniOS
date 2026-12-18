#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-asnrvm]";

COREUTIL_COMMAND(uname)
{
    bool all = false;
    bool selected[7] = {0};
    int option;
    while ((option = cu_getopt(argc, argv, "asnrvmpo", synopsis)) != -1) {
        if (option == 'a') {
            all = true;
            continue;
        }
        const char *names = "snrvmpo";
        const char *found = strchr(names, option);
        if (found)
            selected[found - names] = true;
    }
    if (optind != argc)
        cu_usage(synopsis);

    struct SystemProfile profile;
    if (get_sysinfo(&profile) != 0) {
        cu_fail("get_sysinfo");
        return 1;
    }
    const char *values[7] = {
        "uniOS",  "unios", profile.kernel_commit, profile.kernel_build_debug ? "debug" : "release", "x86_64",
        "x86_64", "uniOS"};
    if (!all) {
        bool any = false;
        for (size_t i = 0; i < 7; i++)
            any = any || selected[i];
        if (!any)
            selected[0] = true;
    }

    CuBuf out = {NULL, 0, 0};
    bool first = true;
    for (size_t i = 0; i < 7; i++) {
        if (!all && !selected[i])
            continue;
        if (!first)
            cu_buf_putc(&out, ' ');
        cu_buf_puts(&out, values[i]);
        first = false;
    }
    cu_buf_putc(&out, '\n');
    const bool ok = cu_write_all(STDOUT_FILENO, out.data, out.size) == CU_COPY_OK;
    free(out.data);
    if (!ok) {
        cu_fail("stdout");
        return 1;
    }
    return 0;
}
