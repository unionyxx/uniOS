#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Path helpers shared by every file-facing app and the shell, so none of
// them re-implements joining, parent derivation or name extraction. All
// bounded writes NUL-terminate; NULL inputs degrade to "" or "/".

// Last component of path ("" for NULL/empty). A trailing slash yields the
// slash itself, so callers can detect directory-style paths.
const char *path_basename(const char *path);

// base + "/" + name into out. An empty base yields name alone; trailing
// slashes on base collapse to one separator (root stays "/").
void path_join(const char *base, const char *name, char *out, size_t out_size);

// Directory portion of path into out ("/" for root, relative names and
// NULL). Trailing slashes are stripped first.
void path_parent(const char *path, char *out, size_t out_size);

// True for paths in the persistent storage namespaces (/data, /Users, and
// /Volumes), whose mounts normally follow the system storage mode.
bool path_is_storage(const char *path);

#ifdef __cplusplus
}
#endif
