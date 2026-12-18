#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "grp.h"
#include "pwd.h"

// Accounts and groups are read from these colon-separated files, one entry
// per line, as on every Unix:
//   passwd: name:password:uid:gid:full name:home directory:shell
//   group:  name:password:gid:member,member,...
// Blank lines and lines that start with '#' are ignored.

#define ACCOUNT_LINE 512
#define ACCOUNT_FIELDS 8

// Turns one line of a file into `entry` when it matches `key`. Returns 0 for
// a match, 1 when the line is not the one wanted, or an errno value.
typedef int (*Fill)(char *line, const void *key, void *entry, char *buffer, size_t bufsize);

static FILE *g_passwd_stream;
static FILE *g_group_stream;

// Splits `line` at colons in place and strips its line ending. Returns the
// number of fields, or 0 for a comment, an empty line or a malformed one.
static int split_fields(char *line, char *fields[], int max)
{
    if (*line == '\0' || *line == '#')
        return 0;
    char *end = line + strlen(line);
    while (end > line && (end[-1] == '\n' || end[-1] == '\r'))
        *--end = '\0';
    if (end == line)
        return 0;

    int count = 0;
    char *next = line;
    for (;;) {
        if (count == max)
            return 0;
        fields[count++] = next;
        char *colon = strchr(next, ':');
        if (!colon)
            return count;
        *colon = '\0';
        next = colon + 1;
    }
}

// Copies `text` to `*cursor`, which must have room, and advances it.
static char *store(char **cursor, const char *text)
{
    char *placed = *cursor;
    const size_t length = strlen(text) + 1;
    memcpy(placed, text, length);
    *cursor += length;
    return placed;
}

static bool parse_id(const char *text, uint32_t *out)
{
    if (*text < '0' || *text > '9')
        return false;
    uint64_t value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > (UINT32_MAX - (uint64_t)(*text - '0')) / 10)
            return false;
        value = value * 10 + (uint64_t)(*text - '0');
    }
    *out = (uint32_t)value;
    return true;
}

// ---- passwd -----------------------------------------------------------------

typedef struct
{
    bool by_uid;
    const char *name;
    uid_t uid;
} PasswdKey;

static int passwd_from_line(char *line, const void *raw_key, void *raw_entry, char *buffer, size_t bufsize)
{
    const PasswdKey *key = raw_key;
    struct passwd *pwd = raw_entry;
    char *fields[ACCOUNT_FIELDS];
    if (split_fields(line, fields, ACCOUNT_FIELDS) < 7)
        return 1;

    uint32_t uid = 0;
    uint32_t gid = 0;
    if (!parse_id(fields[2], &uid) || !parse_id(fields[3], &gid))
        return 1;
    // Without a name and without a user id every well-formed line matches.
    if (key->by_uid) {
        if (uid != key->uid)
            return 1;
    } else if (key->name && strcmp(fields[0], key->name) != 0) {
        return 1;
    }

    static const int strings[5] = {0, 1, 4, 5, 6};
    size_t needed = 0;
    for (size_t i = 0; i < 5; i++)
        needed += strlen(fields[strings[i]]) + 1;
    if (needed > bufsize)
        return ERANGE;

    char *cursor = buffer;
    pwd->pw_name = store(&cursor, fields[0]);
    pwd->pw_passwd = store(&cursor, fields[1]);
    pwd->pw_uid = (uid_t)uid;
    pwd->pw_gid = (gid_t)gid;
    pwd->pw_gecos = store(&cursor, fields[4]);
    pwd->pw_dir = store(&cursor, fields[5]);
    pwd->pw_shell = store(&cursor, fields[6]);
    return 0;
}

// ---- group ------------------------------------------------------------------

typedef struct
{
    bool by_gid;
    const char *name;
    gid_t gid;
} GroupKey;

// The member names are stored first, so their pointers can name them; the
// pointer array follows, aligned.
static int group_from_line(char *line, const void *raw_key, void *raw_entry, char *buffer, size_t bufsize)
{
    const GroupKey *key = raw_key;
    struct group *grp = raw_entry;
    char *fields[ACCOUNT_FIELDS];
    const int count = split_fields(line, fields, ACCOUNT_FIELDS);
    if (count < 3)
        return 1;

    uint32_t gid = 0;
    if (!parse_id(fields[2], &gid))
        return 1;
    if (key->by_gid) {
        if (gid != key->gid)
            return 1;
    } else if (key->name && strcmp(fields[0], key->name) != 0) {
        return 1;
    }

    const char *members = count >= 4 ? fields[3] : "";
    size_t member_count = 0;
    size_t member_bytes = 0;
    for (const char *p = members; *p;) {
        const char *comma = strchr(p, ',');
        const size_t length = comma ? (size_t)(comma - p) : strlen(p);
        if (length > 0) {
            member_count++;
            member_bytes += length + 1;
        }
        p = comma ? comma + 1 : p + length;
    }

    const size_t pointer = sizeof(char *);
    size_t needed = strlen(fields[0]) + 1 + strlen(fields[1]) + 1 + member_bytes;
    needed = (needed + pointer - 1) & ~(pointer - 1);
    needed += (member_count + 1) * pointer;
    if (needed > bufsize)
        return ERANGE;

    char *cursor = buffer;
    grp->gr_name = store(&cursor, fields[0]);
    grp->gr_passwd = store(&cursor, fields[1]);
    grp->gr_gid = (gid_t)gid;

    char **table = (char **)(((uintptr_t)cursor + member_bytes + pointer - 1) & ~(pointer - 1));
    char **slot = table;
    for (const char *p = members; *p;) {
        const char *comma = strchr(p, ',');
        const size_t length = comma ? (size_t)(comma - p) : strlen(p);
        if (length > 0) {
            *slot++ = cursor;
            memcpy(cursor, p, length);
            cursor[length] = '\0';
            cursor += length + 1;
        }
        p = comma ? comma + 1 : p + length;
    }
    *slot = NULL;
    grp->gr_mem = table;
    return 0;
}

// ---- reading ----------------------------------------------------------------

// Reads one line of at most ACCOUNT_LINE - 1 characters without its line
// ending. Returns 1 for a line, 0 at the end of the file, and -1 when the
// line was too long: the rest of it is skipped, since a record longer than
// the buffer cannot be returned whole in any case.
static int read_line(FILE *file, char *line)
{
    if (!fgets(line, ACCOUNT_LINE, file))
        return 0;
    size_t length = strlen(line);
    if (length > 0 && line[length - 1] == '\n') {
        line[--length] = '\0';
        if (length > 0 && line[length - 1] == '\r')
            line[length - 1] = '\0';
        return 1;
    }
    if (feof(file))
        return 1; // the last line has no line ending
    // The buffer filled before the line ended: the line is complete only
    // when nothing but its line ending was left.
    const int next = fgetc(file);
    if (next == EOF || next == '\n')
        return 1;
    for (int trailing = next; trailing != EOF && trailing != '\n'; trailing = fgetc(file)) {
    }
    return -1;
}

// Reads `path` from the start until `fill` reports a match: 0 for a match, 1
// when nothing matches, or an errno value.
static int scan_file(const char *path, const void *key, void *entry, char *buffer, size_t bufsize, Fill fill)
{
    FILE *file = fopen(path, "r");
    if (!file)
        return errno;
    char line[ACCOUNT_LINE];
    int result = 1;
    for (;;) {
        const int read = read_line(file, line);
        if (read == 0)
            break;
        if (read < 0)
            continue;
        result = fill(line, key, entry, buffer, bufsize);
        if (result != 1)
            break;
    }
    fclose(file);
    return result;
}

// Reads the next entry of a stream that stays open across calls, and closes
// the stream at the end of the file.
static void *next_entry(FILE **stream, const char *path, const void *key, void *entry, char *buffer, size_t bufsize,
                        Fill fill)
{
    if (!*stream) {
        *stream = fopen(path, "r");
        if (!*stream)
            return NULL;
    }
    char line[ACCOUNT_LINE];
    for (;;) {
        const int read = read_line(*stream, line);
        if (read == 0)
            break;
        if (read < 0)
            continue;
        if (fill(line, key, entry, buffer, bufsize) == 0)
            return entry;
    }
    fclose(*stream);
    *stream = NULL;
    return NULL;
}

static struct passwd g_passwd;
static char g_passwd_buffer[1024];
static struct group g_group;
static char g_group_buffer[1024];

// ---- passwd -----------------------------------------------------------------

int getpwnam_r(const char *name, struct passwd *pwd, char *buffer, size_t bufsize, struct passwd **result)
{
    if (result)
        *result = NULL;
    if (!name || !pwd || (!buffer && bufsize != 0))
        return EINVAL;
    const PasswdKey key = {false, name, 0};
    // No match is a successful empty answer.
    const int scan = scan_file("/etc/passwd", &key, pwd, buffer, bufsize, passwd_from_line);
    if (scan == 0 && result)
        *result = pwd;
    return scan == 1 ? 0 : scan;
}

int getpwuid_r(uid_t uid, struct passwd *pwd, char *buffer, size_t bufsize, struct passwd **result)
{
    if (result)
        *result = NULL;
    if (!pwd || (!buffer && bufsize != 0))
        return EINVAL;
    const PasswdKey key = {true, NULL, uid};
    // No match is a successful empty answer.
    const int scan = scan_file("/etc/passwd", &key, pwd, buffer, bufsize, passwd_from_line);
    if (scan == 0 && result)
        *result = pwd;
    return scan == 1 ? 0 : scan;
}

struct passwd *getpwnam(const char *name)
{
    struct passwd *found = NULL;
    getpwnam_r(name, &g_passwd, g_passwd_buffer, sizeof(g_passwd_buffer), &found);
    return found;
}

struct passwd *getpwuid(uid_t uid)
{
    struct passwd *found = NULL;
    getpwuid_r(uid, &g_passwd, g_passwd_buffer, sizeof(g_passwd_buffer), &found);
    return found;
}

char *getlogin(void)
{
    // uniOS has no login-session database: the current account is the passwd
    // entry for the effective uid, so do not consult LOGNAME or a terminal.
    struct passwd *account = getpwuid(geteuid());
    return account ? account->pw_name : NULL;
}

void setpwent(void)
{
    if (g_passwd_stream) {
        fclose(g_passwd_stream);
        g_passwd_stream = NULL;
    }
}

struct passwd *getpwent(void)
{
    const PasswdKey any = {false, NULL, 0};
    return (struct passwd *)next_entry(&g_passwd_stream, "/etc/passwd", &any, &g_passwd, g_passwd_buffer,
                                       sizeof(g_passwd_buffer), passwd_from_line);
}

void endpwent(void)
{
    setpwent();
}

// ---- group ------------------------------------------------------------------

int getgrnam_r(const char *name, struct group *grp, char *buffer, size_t bufsize, struct group **result)
{
    if (result)
        *result = NULL;
    if (!name || !grp || (!buffer && bufsize != 0))
        return EINVAL;
    const GroupKey key = {false, name, 0};
    // No match is a successful empty answer.
    const int scan = scan_file("/etc/group", &key, grp, buffer, bufsize, group_from_line);
    if (scan == 0 && result)
        *result = grp;
    return scan == 1 ? 0 : scan;
}

int getgrgid_r(gid_t gid, struct group *grp, char *buffer, size_t bufsize, struct group **result)
{
    if (result)
        *result = NULL;
    if (!grp || (!buffer && bufsize != 0))
        return EINVAL;
    const GroupKey key = {true, NULL, gid};
    // No match is a successful empty answer.
    const int scan = scan_file("/etc/group", &key, grp, buffer, bufsize, group_from_line);
    if (scan == 0 && result)
        *result = grp;
    return scan == 1 ? 0 : scan;
}

struct group *getgrnam(const char *name)
{
    struct group *found = NULL;
    getgrnam_r(name, &g_group, g_group_buffer, sizeof(g_group_buffer), &found);
    return found;
}

struct group *getgrgid(gid_t gid)
{
    struct group *found = NULL;
    getgrgid_r(gid, &g_group, g_group_buffer, sizeof(g_group_buffer), &found);
    return found;
}

void setgrent(void)
{
    if (g_group_stream) {
        fclose(g_group_stream);
        g_group_stream = NULL;
    }
}

struct group *getgrent(void)
{
    const GroupKey any = {false, NULL, 0};
    return (struct group *)next_entry(&g_group_stream, "/etc/group", &any, &g_group, g_group_buffer,
                                      sizeof(g_group_buffer), group_from_line);
}

void endgrent(void)
{
    setgrent();
}
