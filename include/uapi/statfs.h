#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Filesystem capacity in f_bsize units. FAT uses its cluster size; pseudo
// filesystems with no fixed block capacity report zero blocks and free space.
struct statfs
{
    int64_t f_type;
    int64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t f_fsid[2];
    uint64_t f_namelen;
    uint64_t f_frsize;
    uint64_t f_flags;
    uint64_t f_spare[4];
};

#define STATFS_UNIFS_MAGIC 0x554E494653u
#define STATFS_FAT_MAGIC 0x4D44u

#ifdef __cplusplus
}
#endif
