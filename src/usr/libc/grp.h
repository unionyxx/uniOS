#pragma once

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

// A group of /etc/group: name, password marker, group id and members.
struct group
{
    char *gr_name;
    char *gr_passwd;
    gid_t gr_gid;
    char **gr_mem; // member names, ending with NULL
};

// Lookup by name or by group id. NULL when there is no such group.
struct group *getgrnam(const char *name);
struct group *getgrgid(gid_t gid);

// Sequential reading, like the passwd functions.
void setgrent(void);
struct group *getgrent(void);
void endgrent(void);

// Reentrant forms, like the passwd ones. The member names and their pointer
// array live in `buffer`.
int getgrnam_r(const char *name, struct group *grp, char *buffer, size_t bufsize, struct group **result);
int getgrgid_r(gid_t gid, struct group *grp, char *buffer, size_t bufsize, struct group **result);

#ifdef __cplusplus
}
#endif
