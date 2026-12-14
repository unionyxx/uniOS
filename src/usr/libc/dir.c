#include "dir.h"

#include <dirent.h>
#include <string.h>

bool dir_open(Dir *d, const char *path)
{
    d->dir = opendir(path);
    d->name[0] = '\0';
    d->is_dir = false;
    return d->dir != NULL;
}

bool dir_next(Dir *d)
{
    if (!d->dir)
        return false;
    struct dirent *entry = readdir(d->dir);
    if (!entry)
        return false;
    strlcpy(d->name, entry->d_name, sizeof(d->name));
    d->is_dir = entry->d_type == DT_DIR;
    return true;
}

void dir_close(Dir *d)
{
    if (d->dir) {
        closedir(d->dir);
        d->dir = NULL;
    }
}
