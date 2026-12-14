#pragma once
#include <dirent.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Simple directory iteration: one entry per dir_next call, the name landing
// in d->name and its type in d->is_dir. "." and ".." are skipped so no
// caller filters them by hand. A Dir that failed to open iterates zero
// entries and closes cleanly, so the open check is optional for
// best-effort walks.
typedef struct Dir
{
    DIR *dir;
    char name[256];
    bool is_dir;
} Dir;

bool dir_open(Dir *d, const char *path);
bool dir_next(Dir *d);
void dir_close(Dir *d);

#ifdef __cplusplus
}
#endif
