#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <uapi/fcntl.h>

#ifdef __cplusplus
extern "C" {
#endif

// Seek Constants and O_* open flags live in <uapi/fcntl.h>.

enum
{
    VOLUME_FLAG_MOUNTED = 1u << 0,
    VOLUME_FLAG_WRITABLE = 1u << 1,
    VOLUME_FLAG_SYSTEM_DATA = 1u << 2,
    VOLUME_FLAG_STORAGE_DEVICE = 1u << 3,
};

enum
{
    STORAGE_MODE_OFF = 0,
    STORAGE_MODE_READ_ONLY = 1,
    STORAGE_MODE_WRITABLE = 2,
};

struct VolumeInfo
{
    char display_name[64];
    char mount_path[64];
    char source_device[32];
    uint32_t flags;
};

#ifdef __cplusplus
}
#endif
