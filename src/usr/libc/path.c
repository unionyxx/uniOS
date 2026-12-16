#include "path.h"

#include <string.h>

const char *path_basename(const char *path)
{
    if (!path || !path[0])
        return "";
    const char *slash = strrchr(path, '/');
    if (!slash)
        return path;
    return slash[1] ? slash + 1 : slash;
}

void path_join(const char *base, const char *name, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    out[0] = '\0';
    if (!base || !base[0]) {
        strlcpy(out, name ? name : "", out_size);
        return;
    }
    strlcpy(out, base, out_size);
    size_t len = strlen(out);
    if (len > 1 && out[len - 1] == '/')
        out[len - 1] = '\0';
    if (strcmp(out, "/") != 0)
        strncat(out, "/", out_size - strlen(out) - 1);
    strncat(out, name ? name : "", out_size - strlen(out) - 1);
}

void path_parent(const char *path, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    if (!path || !path[0] || strcmp(path, "/") == 0) {
        strlcpy(out, "/", out_size);
        return;
    }
    strlcpy(out, path, out_size);
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/') {
        out[len - 1] = '\0';
        len--;
    }
    char *slash = strrchr(out, '/');
    if (!slash || slash == out) {
        strlcpy(out, "/", out_size);
        return;
    }
    *slash = '\0';
}

bool path_is_storage(const char *path)
{
    if (!path || !path[0])
        return false;
    return strcmp(path, "/data") == 0 || strncmp(path, "/data/", 6) == 0 || strcmp(path, "/Users") == 0 ||
           strncmp(path, "/Users/", 7) == 0 || strcmp(path, "/Volumes") == 0 || strncmp(path, "/Volumes/", 9) == 0;
}
