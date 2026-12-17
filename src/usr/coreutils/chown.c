#include <grp.h>
#include <pwd.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-Rh] owner[:group] file ...";

typedef struct
{
    uid_t owner;
    gid_t group;
    bool recursive;
} ChownContext;

static bool user_id(const char *text, uid_t *out)
{
    struct passwd *account = getpwnam(text);
    if (account) {
        *out = account->pw_uid;
        return true;
    }
    uint64_t value;
    if (!cu_parse_u64(text, &value) || value > UINT32_MAX)
        return false;
    *out = (uid_t)value;
    return true;
}

static bool group_id(const char *text, gid_t *out)
{
    struct group *group = getgrnam(text);
    if (group) {
        *out = group->gr_gid;
        return true;
    }
    uint64_t value;
    if (!cu_parse_u64(text, &value) || value > UINT32_MAX)
        return false;
    *out = (gid_t)value;
    return true;
}

static bool change_owner(const char *path, void *raw)
{
    const ChownContext *context = raw;
    if (chown(path, context->owner, context->group) == 0)
        return true;
    cu_fail(path);
    return false;
}

COREUTIL_COMMAND(chown)
{
    ChownContext context = {.owner = (uid_t)-1, .group = (gid_t)-1};
    int option;
    while ((option = cu_getopt(argc, argv, "Rh", synopsis)) != -1) {
        if (option == 'R')
            context.recursive = true;
        // There are no symbolic links for -h to affect.
    }
    if (optind + 1 >= argc)
        cu_usage(synopsis);

    const char *specification = argv[optind++];
    const char *colon = strchr(specification, ':');
    char owner[256];
    if (colon) {
        const size_t length = (size_t)(colon - specification);
        if (length >= sizeof(owner)) {
            cu_error("invalid owner: %s", specification);
            return 2;
        }
        memcpy(owner, specification, length);
        owner[length] = '\0';
        if (length != 0 && !user_id(owner, &context.owner)) {
            cu_error("invalid user: %s", owner);
            return 2;
        }
        if (colon[1] != '\0') {
            if (!group_id(colon + 1, &context.group)) {
                cu_error("invalid group: %s", colon + 1);
                return 2;
            }
        } else if (length != 0) {
            struct passwd *account = getpwnam(owner);
            if (!account)
                account = getpwuid(context.owner);
            context.group = account ? account->pw_gid : (gid_t)-1;
        }
    } else if (!user_id(specification, &context.owner)) {
        cu_error("invalid user: %s", specification);
        return 2;
    }

    int status = 0;
    for (int i = optind; i < argc; i++) {
        if (!cu_apply_tree(argv[i], context.recursive, 0, change_owner, &context))
            status = 1;
    }
    return status;
}
