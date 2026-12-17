#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-u|-g|-G] [-r] [-n] [user]";

static void put_id(CuBuf *out, uint32_t id, const char *name, bool names)
{
    if (names && name)
        cu_buf_puts(out, name);
    else
        cu_buf_put_u64(out, id);
}

static void put_named_id(CuBuf *out, uint32_t id, const char *name)
{
    cu_buf_put_u64(out, id);
    if (name) {
        cu_buf_putc(out, '(');
        cu_buf_puts(out, name);
        cu_buf_putc(out, ')');
    }
}

COREUTIL_COMMAND(id)
{
    char mode = '\0';
    bool real = false;
    bool names = false;
    int option;
    while ((option = cu_getopt(argc, argv, "ugGrn", synopsis)) != -1) {
        if (option == 'u' || option == 'g' || option == 'G')
            mode = (char)option;
        else if (option == 'r')
            real = true;
        else
            names = true;
    }
    if (names && mode == '\0')
        cu_usage(synopsis);
    if (optind + 1 < argc)
        cu_usage(synopsis);

    uid_t uid = real ? getuid() : geteuid();
    gid_t gid = real ? getgid() : getegid();
    if (optind < argc) {
        struct passwd *account = getpwnam(argv[optind]);
        if (!account) {
            uint64_t numeric;
            if (cu_parse_u64(argv[optind], &numeric) && numeric <= UINT32_MAX)
                account = getpwuid((uid_t)numeric);
        }
        if (!account) {
            cu_error("%s: no such user", argv[optind]);
            return 1;
        }
        uid = account->pw_uid;
        gid = account->pw_gid;
    }

    struct passwd *account = getpwuid(uid);
    struct group *group = getgrgid(gid);
    const char *user_name = account ? account->pw_name : NULL;
    const char *group_name = group ? group->gr_name : NULL;
    if (mode == 'u' || mode == 'g') {
        CuBuf out = {NULL, 0, 0};
        put_id(&out, mode == 'u' ? uid : gid, mode == 'u' ? user_name : group_name, names);
        cu_buf_putc(&out, '\n');
        const bool ok = cu_write_all(STDOUT_FILENO, out.data, out.size) == CU_COPY_OK;
        free(out.data);
        return ok ? 0 : 1;
    }

    gid_t groups[32];
    int group_count = getgroups(32, groups);
    if (group_count < 0) {
        cu_fail("getgroups");
        return 1;
    }
    bool have_primary = false;
    for (int i = 0; i < group_count; i++)
        have_primary = have_primary || groups[i] == gid;

    CuBuf out = {NULL, 0, 0};
    if (mode == '\0') {
        cu_buf_puts(&out, "uid=");
        put_named_id(&out, uid, user_name);
        cu_buf_puts(&out, " gid=");
        put_named_id(&out, gid, group_name);
        cu_buf_puts(&out, " groups=");
    }
    bool first = true;
    if (!have_primary) {
        if (mode == '\0')
            put_named_id(&out, gid, group_name);
        else
            put_id(&out, gid, group_name, names);
        first = false;
    }
    for (int i = 0; i < group_count; i++) {
        struct group *entry = getgrgid(groups[i]);
        if (!first)
            cu_buf_putc(&out, ',');
        if (mode == '\0')
            put_named_id(&out, groups[i], entry ? entry->gr_name : NULL);
        else
            put_id(&out, groups[i], entry ? entry->gr_name : NULL, names);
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
