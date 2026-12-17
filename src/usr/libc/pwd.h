#pragma once

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

// An account of /etc/passwd: name, password marker, user id, primary group
// id, full name, home directory and login shell.
struct passwd
{
    char *pw_name;
    char *pw_passwd;
    uid_t pw_uid;
    gid_t pw_gid;
    char *pw_gecos;
    char *pw_dir;
    char *pw_shell;
};

// Lookup by name or by user id. NULL when there is no such account.
struct passwd *getpwnam(const char *name);
struct passwd *getpwuid(uid_t uid);

// Sequential reading: setpwent rewinds, getpwent returns the next account and
// NULL at the end, endpwent closes the file.
void setpwent(void);
struct passwd *getpwent(void);
void endpwent(void);

// Reentrant forms. The strings live in `buffer`: a buffer that is too small
// fails with ERANGE. *result is NULL when nothing matches or on failure.
int getpwnam_r(const char *name, struct passwd *pwd, char *buffer, size_t bufsize, struct passwd **result);
int getpwuid_r(uid_t uid, struct passwd *pwd, char *buffer, size_t bufsize, struct passwd **result);

#ifdef __cplusplus
}
#endif
