#pragma once
#include <kernel/fs/block_dev.h>
#include <kernel/sync/mutex.h>
#include <stdint.h>
#include <uapi/statfs.h>

struct FAT32Filesystem
{
    BlockDevice *dev;
    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t reserved_sectors;
    uint32_t fat_count;
    uint32_t sectors_per_fat;
    uint32_t root_dir_cluster;
    uint32_t fsinfo_sector;
    uint32_t total_sectors;
    uint32_t cluster_count;
    uint32_t next_free_cluster;
    uint32_t free_cluster_count;
    // Set when in-memory free-space state diverges from the on-disk FSInfo
    // sector; the sector is rewritten lazily on sync instead of on every
    // cluster allocation/free.
    bool fsinfo_dirty;
    // One write-through FAT sector, avoiding a device read for every entry in
    // a sequential allocation or cluster-chain walk. Any failed write forces
    // the next lookup to reload from disk.
    uint64_t fat_cache_sector;
    uint8_t *fat_cache_data;
    bool fat_cache_valid;
    // Serializes every FAT/directory mutation (and the read-modify-write
    // walks behind them). Device I/O can block, so waiters must sleep rather
    // than spin with preemption disabled. Zero-initialized mounts are valid.
    Mutex lock;
    char volume_label[64];
};

struct VNode;

bool fat32_parse_boot_sector(const uint8_t *boot_sector, FAT32Filesystem *fs_out);
bool fat32_name_requires_lfn(const char *name);
void fat32_format_short_name(const char *name, uint32_t suffix, uint8_t out[11]);
bool fat32_init(BlockDevice *dev, FAT32Filesystem *fs_out);
// Test/debug hook for corruption injected directly through the block device.
void fat32_cache_invalidate(FAT32Filesystem *fs);

VNode *fat32_get_root(FAT32Filesystem *fs);
// Snapshot total and free data clusters as statfs capacity.
int fat32_statfs(VNode *root, struct statfs *out);

// FAT directory coordinates keep file identity stable when a zero-length file
// acquires its first cluster, and distinguish different zero-length files.
bool fat32_vnodes_same_file(const VNode *a, const VNode *b);

// Returns the block device backing a FAT32 file vnode, or nullptr.
BlockDevice *fat32_vnode_device(VNode *node);
