#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Directory iteration over SYS_GETDENTS: one entry per dir_next call, the
// name landing in d->name. "." and ".." are skipped so no caller filters
// them by hand. A Dir that failed to open iterates zero entries and closes
// cleanly, so the open check is optional for best-effort walks.
typedef struct Dir
{
    int fd;
    char name[256];
} Dir;

bool dir_open(Dir *d, const char *path);
bool dir_next(Dir *d);
void dir_close(Dir *d);

#ifdef __cplusplus
}
#endif
