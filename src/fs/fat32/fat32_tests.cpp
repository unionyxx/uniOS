#include <kernel/fs/block_dev.h>
#include <kernel/fs/fat32.h>
#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <libk/kstring.h>
#include <uapi/errno.h>

KTEST(fat32_parse_boot_sector_accepts_valid_sector)
{
    uint8_t sector[512];
    kstring::zero_memory(sector, sizeof(sector));
    sector[11] = 0x00;
    sector[12] = 0x02; // 512 bytes/sector
    sector[13] = 0x08; // sectors/cluster
    sector[14] = 0x20; // reserved sectors low
    sector[16] = 0x02; // FAT count
    sector[36] = 0x80; // sectors per fat
    sector[37] = 0x00;
    sector[44] = 0x02; // root cluster
    sector[48] = 0x01; // fsinfo
    sector[32] = 0x00;
    sector[33] = 0x00;
    sector[34] = 0x02; // total sectors = 131072
    kstring::memcpy(&sector[71], "UNI_OS     ", 11);

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_parse_boot_sector(sector, &fs));
    KTEST_EXPECT_EQ(fs.bytes_per_sector, 512u);
    KTEST_EXPECT_EQ(fs.sectors_per_cluster, 8u);
    KTEST_EXPECT_EQ(fs.fat_count, 2u);
    KTEST_EXPECT_EQ(fs.root_dir_cluster, 2u);
    KTEST_EXPECT(kstring::strcmp(fs.volume_label, "UNI_OS") == 0);
}

KTEST(fat32_parse_boot_sector_rejects_invalid_cluster_size)
{
    uint8_t sector[512];
    kstring::zero_memory(sector, sizeof(sector));
    sector[11] = 0x00;
    sector[12] = 0x02;
    sector[13] = 0x00;
    sector[16] = 0x02;
    sector[36] = 0x20;
    sector[44] = 0x02;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(!fat32_parse_boot_sector(sector, &fs));
}

KTEST(fat32_format_short_name_handles_plain_and_tilde_forms)
{
    uint8_t short_name[11];
    fat32_format_short_name("notes.txt", 0, short_name);
    KTEST_EXPECT(kstring::memcmp(short_name, "NOTES   TXT", 11) == 0);

    fat32_format_short_name("longdocument.txt", 3, short_name);
    KTEST_EXPECT(kstring::memcmp(short_name, "LONGDO~3TXT", 11) == 0);
    KTEST_EXPECT(fat32_name_requires_lfn("longdocument.txt"));
    KTEST_EXPECT(!fat32_name_requires_lfn("README.TXT"));
}

namespace {

// Minimal valid geometry: 512 B/sector, 8 spc, 32 reserved, 2 FATs,
// 128 sectors/FAT, 131072 total sectors.
static void fill_valid_boot_sector(uint8_t *sector)
{
    kstring::zero_memory(sector, 512);
    sector[11] = 0x00;
    sector[12] = 0x02; // 512 bytes/sector
    sector[13] = 0x08; // sectors/cluster
    sector[14] = 0x20; // reserved sectors
    sector[16] = 0x02; // FAT count
    sector[36] = 0x80; // sectors per FAT
    sector[44] = 0x02; // root cluster
    sector[34] = 0x02; // total sectors = 131072
}

} // namespace

KTEST(fat32_parse_boot_sector_rejects_malformed_geometry)
{
    uint8_t sector[512];
    FAT32Filesystem fs = {};

    fill_valid_boot_sector(sector);
    sector[14] = 0x00; // no reserved sectors: FAT would cover the boot sector
    KTEST_EXPECT(!fat32_parse_boot_sector(sector, &fs));

    fill_valid_boot_sector(sector);
    sector[13] = 0x03; // not a power of two
    KTEST_EXPECT(!fat32_parse_boot_sector(sector, &fs));

    fill_valid_boot_sector(sector);
    sector[13] = 0xFF; // beyond the 128-sector cluster maximum
    KTEST_EXPECT(!fat32_parse_boot_sector(sector, &fs));

    fill_valid_boot_sector(sector);
    sector[12] = 0x01; // 256 bytes/sector is unsupported
    KTEST_EXPECT(!fat32_parse_boot_sector(sector, &fs));

    // reserved + fat_count * sectors_per_fat would wrap uint32 (2 * 0x80000001);
    // the parser must compute it in 64-bit and reject.
    fill_valid_boot_sector(sector);
    sector[36] = 0x01;
    sector[37] = 0x00;
    sector[38] = 0x00;
    sector[39] = 0x80; // sectors per FAT = 0x80000001
    KTEST_EXPECT(!fat32_parse_boot_sector(sector, &fs));
}

KTEST(fat32_parse_boot_sector_rejects_out_of_range_root_cluster)
{
    uint8_t sector[512];
    fill_valid_boot_sector(sector);
    // cluster_count = (131072 - 288) / 8 = 16298; cluster 65535 does not exist.
    sector[44] = 0xFF;
    sector[45] = 0xFF;
    FAT32Filesystem fs = {};
    KTEST_EXPECT(!fat32_parse_boot_sector(sector, &fs));
}

namespace {

// RAM-backed block device so the write path can be exercised without real
// storage. Geometry: 256 sectors of 512 B, 8 spc (4 KiB clusters),
// 32 reserved sectors, 2 FATs of 2 sectors. Data starts at sector 36 and
// there are (256 - 36) / 8 = 27 clusters (numbers 2..28).
struct RamDisk
{
    BlockDevice dev;
    uint8_t *data;
    uint64_t reads;
    uint64_t read_calls;
    uint64_t writes;
    uint64_t fail_write_lba;
    bool fail_write_once;
};

constexpr uint64_t RAMDISK_SECTORS = 256;
constexpr uint32_t RAMDISK_SPC = 8;
constexpr uint32_t RAMDISK_RESERVED = 32;
constexpr uint32_t RAMDISK_FAT_SECTORS = 2;
constexpr uint32_t RAMDISK_DATA_START = RAMDISK_RESERVED + 2 * RAMDISK_FAT_SECTORS;

static int64_t ramdisk_read(BlockDevice *dev, uint64_t lba, uint32_t count, void *buffer)
{
    auto *disk = static_cast<RamDisk *>(dev->private_data);
    if (lba + count > RAMDISK_SECTORS)
        return -1;
    kstring::memcpy(buffer, disk->data + lba * 512, static_cast<uint64_t>(count) * 512);
    disk->reads += count;
    disk->read_calls++;
    return count;
}

static int64_t ramdisk_write(BlockDevice *dev, uint64_t lba, uint32_t count, const void *buffer)
{
    auto *disk = static_cast<RamDisk *>(dev->private_data);
    if (lba + count > RAMDISK_SECTORS)
        return -1;
    if (lba == disk->fail_write_lba) {
        if (disk->fail_write_once)
            disk->fail_write_lba = UINT64_MAX;
        return -1;
    }
    kstring::memcpy(disk->data + lba * 512, buffer, static_cast<uint64_t>(count) * 512);
    disk->writes += count;
    return count;
}

static void put_le32(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
    dst[2] = (uint8_t)(value >> 16);
    dst[3] = (uint8_t)(value >> 24);
}

static uint32_t get_le32(const uint8_t *src)
{
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static uint32_t fat_entry(const RamDisk *disk, uint32_t fat_copy, uint32_t cluster)
{
    const uint64_t sector = RAMDISK_RESERVED + fat_copy * RAMDISK_FAT_SECTORS + (cluster * 4) / 512;
    return get_le32(disk->data + sector * 512 + (cluster * 4) % 512) & 0x0FFFFFFF;
}

static void set_fat_entry(RamDisk *disk, uint32_t fat_copy, uint32_t cluster, uint32_t value)
{
    const uint64_t sector = RAMDISK_RESERVED + fat_copy * RAMDISK_FAT_SECTORS + (cluster * 4) / 512;
    put_le32(disk->data + sector * 512 + (cluster * 4) % 512, value);
}

static uint64_t ramdisk_cluster_lba(uint32_t cluster)
{
    return RAMDISK_DATA_START + static_cast<uint64_t>(cluster - 2) * RAMDISK_SPC;
}

static uint8_t *ramdisk_cluster(RamDisk *disk, uint32_t cluster)
{
    return disk->data + ramdisk_cluster_lba(cluster) * 512;
}

static bool bytes_are_zero(const uint8_t *data, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        if (data[i] != 0)
            return false;
    }
    return true;
}

static VNode *create_ramdisk_file(VNode *root, const char *name)
{
    if (root->ops->create(root, name) != 0)
        return nullptr;
    return root->ops->lookup(root, name);
}

static void ramdisk_format(RamDisk *disk)
{
    kstring::zero_memory(disk->data, RAMDISK_SECTORS * 512);
    uint8_t *boot = disk->data;
    boot[510] = 0x55;
    boot[511] = 0xAA;
    boot[11] = 0x00;
    boot[12] = 0x02;        // 512 bytes/sector
    boot[13] = RAMDISK_SPC; // sectors/cluster
    boot[14] = (uint8_t)RAMDISK_RESERVED;
    boot[16] = 0x02; // FAT count
    put_le32(boot + 32, RAMDISK_SECTORS);
    put_le32(boot + 36, RAMDISK_FAT_SECTORS);
    put_le32(boot + 44, 2); // root cluster
    boot[48] = 0x01;        // FSInfo sector

    uint8_t *fsinfo = disk->data + 512;
    put_le32(fsinfo + 0, 0x41615252);
    put_le32(fsinfo + 484, 0x61417272);
    put_le32(fsinfo + 488, 27); // free cluster count
    put_le32(fsinfo + 492, 3);  // next free cluster
    put_le32(fsinfo + 508, 0xAA550000);

    for (uint32_t copy = 0; copy < 2; copy++) {
        uint8_t *fat = disk->data + (RAMDISK_RESERVED + copy * RAMDISK_FAT_SECTORS) * 512;
        put_le32(fat + 0, 0x0FFFFFF8);
        put_le32(fat + 4, 0x0FFFFFFF);
        put_le32(fat + 8, 0x0FFFFFFF); // root directory cluster 2
    }
}

static RamDisk *ramdisk_create()
{
    auto *disk = static_cast<RamDisk *>(malloc(sizeof(RamDisk)));
    if (!disk)
        return nullptr;
    *disk = {};
    disk->data = static_cast<uint8_t *>(malloc(RAMDISK_SECTORS * 512));
    if (!disk->data) {
        free(disk);
        return nullptr;
    }
    disk->dev.name = "ramtest";
    disk->dev.block_size = 512;
    disk->dev.total_blocks = RAMDISK_SECTORS;
    disk->dev.read_blocks = ramdisk_read;
    disk->dev.write_blocks = ramdisk_write;
    disk->dev.private_data = disk;
    disk->fail_write_lba = UINT64_MAX;
    ramdisk_format(disk);
    return disk;
}

static void ramdisk_destroy(RamDisk *disk)
{
    if (!disk)
        return;
    free(disk->data);
    free(disk);
}

} // namespace

KTEST(fat32_read_coalesces_contiguous_clusters)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    VNode *file = create_ramdisk_file(root, "READSEQ.BIN");
    KTEST_EXPECT(file != nullptr);

    static uint8_t input[3 * 4096];
    static uint8_t output[3 * 4096];
    for (size_t i = 0; i < sizeof(input); i++)
        input[i] = static_cast<uint8_t>(i % 251);
    KTEST_EXPECT_EQ(file->ops->write(file, input, sizeof(input), 0, nullptr), static_cast<int64_t>(sizeof(input)));

    disk->reads = 0;
    disk->read_calls = 0;
    kstring::zero_memory(output, sizeof(output));
    KTEST_EXPECT_EQ(file->ops->read(file, output, sizeof(output), 0, nullptr), static_cast<int64_t>(sizeof(output)));
    KTEST_EXPECT(kstring::memcmp(input, output, sizeof(input)) == 0);
    KTEST_EXPECT_EQ(disk->read_calls, 1u);
    KTEST_EXPECT_EQ(disk->reads, 3u * RAMDISK_SPC);

    vfs_close_vnode(file);
    KTEST_EXPECT_EQ(root->ops->unlink(root, "READSEQ.BIN"), 0);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_write_coalesces_aligned_sectors_and_skips_rmw)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);

    KTEST_EXPECT_EQ(root->ops->create(root, "TEST.TXT"), 0);
    VNode *file = root->ops->lookup(root, "TEST.TXT");
    KTEST_EXPECT(file != nullptr);

    // Two 4 KiB writes through the aligned path; each must extend the chain
    // by one cluster and land as whole-sector writes.
    uint8_t pattern_a[4096], pattern_b[4096], readback[8192];
    for (uint32_t i = 0; i < 4096; i++) {
        pattern_a[i] = (uint8_t)(i * 7 + 1);
        pattern_b[i] = (uint8_t)(i * 13 + 5);
    }
    KTEST_EXPECT_EQ(file->ops->write(file, pattern_a, 4096, 0, nullptr), 4096);
    KTEST_EXPECT_EQ(file->ops->write(file, pattern_b, 4096, 4096, nullptr), 4096);
    KTEST_EXPECT_EQ(file->size, 8192u);

    // Fresh allocations follow the FSInfo hint: contiguous clusters 3 and 4
    // in both FAT copies.
    for (uint32_t copy = 0; copy < 2; copy++) {
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 3), 4u);
        KTEST_EXPECT(fat_entry(disk, copy, 4) >= 0x0FFFFFF8u);
    }

    // Data integrity across the read path.
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 8192, 0, nullptr), 8192);
    KTEST_EXPECT(kstring::memcmp(readback, pattern_a, 4096) == 0);
    KTEST_EXPECT(kstring::memcmp(readback + 4096, pattern_b, 4096) == 0);

    // Aligned overwrite of existing data must not pre-read anything: no
    // partial sectors, no size change, no directory reload.
    const uint64_t reads_before = disk->reads;
    KTEST_EXPECT_EQ(file->ops->write(file, pattern_b, 4096, 0, nullptr), 4096);
    KTEST_EXPECT_EQ(disk->reads, reads_before);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 4096, 0, nullptr), 4096);
    KTEST_EXPECT(kstring::memcmp(readback, pattern_b, 4096) == 0);

    // Partial-sector writes still take the read-modify-write path and must
    // preserve the surrounding bytes.
    uint8_t patch[100];
    kstring::memset(patch, 0xCC, sizeof(patch));
    KTEST_EXPECT_EQ(file->ops->write(file, patch, sizeof(patch), 50, nullptr), (int64_t)sizeof(patch));
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 512, 0, nullptr), 512);
    KTEST_EXPECT(kstring::memcmp(readback, pattern_b, 50) == 0);
    KTEST_EXPECT(kstring::memcmp(readback + 50, patch, sizeof(patch)) == 0);
    KTEST_EXPECT(kstring::memcmp(readback + 150, pattern_b + 150, 512 - 150) == 0);

    // Unaligned write crossing the 4 KiB cluster boundary into cluster 4.
    uint8_t cross[200];
    kstring::memset(cross, 0xDD, sizeof(cross));
    KTEST_EXPECT_EQ(file->ops->write(file, cross, sizeof(cross), 4000, nullptr), (int64_t)sizeof(cross));
    KTEST_EXPECT_EQ(file->ops->read(file, readback, sizeof(cross), 4000, nullptr), (int64_t)sizeof(cross));
    KTEST_EXPECT(kstring::memcmp(readback, cross, sizeof(cross)) == 0);

    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_fsinfo_updates_lazily_on_sync)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);

    const uint8_t *fsinfo_sector = disk->data + 512;
    KTEST_EXPECT_EQ(get_le32(fsinfo_sector + 488), 27u);

    // Allocation moves the in-memory free count but must not rewrite FSInfo.
    KTEST_EXPECT_EQ(root->ops->create(root, "A.TXT"), 0);
    VNode *file = root->ops->lookup(root, "A.TXT");
    KTEST_EXPECT(file != nullptr);
    uint8_t byte = 0x42;
    KTEST_EXPECT_EQ(file->ops->write(file, &byte, 1, 0, nullptr), 1);
    KTEST_EXPECT_EQ(get_le32(fsinfo_sector + 488), 27u);

    // Sync persists the lazy state.
    KTEST_EXPECT(root->ops->sync != nullptr);
    KTEST_EXPECT_EQ(root->ops->sync(root), 0);
    KTEST_EXPECT_EQ(get_le32(fsinfo_sector + 488), 26u);
    KTEST_EXPECT_EQ(get_le32(fsinfo_sector + 492), 4u);

    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_truncate_grows_unallocated_file_with_zeroes)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "GROW.BIN");
    KTEST_EXPECT(file != nullptr);

    // A new allocation must never expose the previous owner's data.
    for (uint32_t cluster = 3; cluster <= 5; cluster++)
        kstring::memset(ramdisk_cluster(disk, cluster), 0xA5, 4096);

    uint64_t writes_before = disk->writes;
    KTEST_EXPECT_EQ(file->ops->truncate(file, 0), 0);
    KTEST_EXPECT_EQ(disk->writes, writes_before); // same-size empty truncate is a no-op

    constexpr uint32_t new_size = 10000;
    KTEST_EXPECT_EQ(file->ops->truncate(file, new_size), 0);
    KTEST_EXPECT_EQ(file->size, new_size);
    KTEST_EXPECT_EQ(file->inode_id, 3u);
    for (uint32_t copy = 0; copy < 2; copy++) {
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 3), 4u);
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 4), 5u);
        KTEST_EXPECT(fat_entry(disk, copy, 5) >= 0x0FFFFFF8u);
    }

    uint8_t *readback = static_cast<uint8_t *>(malloc(new_size));
    KTEST_EXPECT(readback != nullptr);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, new_size, 0, nullptr), new_size);
    KTEST_EXPECT(bytes_are_zero(readback, new_size));
    uint8_t byte = 0xFF;
    KTEST_EXPECT_EQ(file->ops->read(file, &byte, 1, new_size, nullptr), 0);

    writes_before = disk->writes;
    KTEST_EXPECT_EQ(file->ops->truncate(file, new_size), 0);
    KTEST_EXPECT_EQ(disk->writes, writes_before);
    KTEST_EXPECT_EQ(file->ops->truncate(file, static_cast<uint64_t>(UINT32_MAX) + 1), -EFBIG);
    KTEST_EXPECT_EQ(file->size, new_size);

    // A fresh lookup proves that both directory fields were persisted.
    VNode *reopened = root->ops->lookup(root, "GROW.BIN");
    KTEST_EXPECT(reopened != nullptr);
    KTEST_EXPECT_EQ(reopened->size, new_size);
    KTEST_EXPECT_EQ(reopened->inode_id, 3u);

    vfs_close_vnode(reopened);
    free(readback);
    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_truncate_shrink_partial_boundary_and_zero)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "SHRINK.BIN");
    KTEST_EXPECT(file != nullptr);

    constexpr uint32_t old_size = 10000;
    uint8_t *pattern = static_cast<uint8_t *>(malloc(old_size));
    uint8_t *readback = static_cast<uint8_t *>(malloc(old_size));
    KTEST_EXPECT(pattern != nullptr && readback != nullptr);
    for (uint32_t i = 0; i < old_size; i++)
        pattern[i] = static_cast<uint8_t>(i * 11 + 3);
    KTEST_EXPECT_EQ(file->ops->write(file, pattern, old_size, 0, nullptr), old_size);

    // Keep cluster 4, free cluster 5, preserve the prefix, and zero the whole
    // retained cluster tail rather than only the bytes removed by this call.
    KTEST_EXPECT_EQ(file->ops->truncate(file, 5000), 0);
    KTEST_EXPECT_EQ(file->size, 5000u);
    for (uint32_t copy = 0; copy < 2; copy++) {
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 3), 4u);
        KTEST_EXPECT(fat_entry(disk, copy, 4) >= 0x0FFFFFF8u);
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 5), 0u);
    }
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 5000, 0, nullptr), 5000);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, 5000) == 0);
    KTEST_EXPECT(bytes_are_zero(ramdisk_cluster(disk, 4) + 5000 % 4096, 4096 - 5000 % 4096));

    // Simulate stale slack on an existing filesystem. Growing within the same
    // cluster must still return zeroes for every byte after the old EOF.
    kstring::memset(ramdisk_cluster(disk, 4) + 5000 % 4096, 0xEE, 512);
    KTEST_EXPECT_EQ(file->ops->truncate(file, 5500), 0);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 5500, 0, nullptr), 5500);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, 5000) == 0);
    KTEST_EXPECT(bytes_are_zero(readback + 5000, 500));

    // A cluster-aligned EOF frees the entire trailing cluster. Regrowth gets a
    // fresh zeroed allocation, and truncating to zero clears the first cluster.
    KTEST_EXPECT_EQ(file->ops->truncate(file, 4096), 0);
    KTEST_EXPECT_EQ(file->ops->truncate(file, 4200), 0);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 4200, 0, nullptr), 4200);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, 4096) == 0);
    KTEST_EXPECT(bytes_are_zero(readback + 4096, 104));

    KTEST_EXPECT_EQ(file->ops->truncate(file, 0), 0);
    KTEST_EXPECT_EQ(file->size, 0u);
    KTEST_EXPECT_EQ(file->inode_id, 0u);
    for (uint32_t copy = 0; copy < 2; copy++) {
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 3), 0u);
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 4), 0u);
    }
    VNode *reopened = root->ops->lookup(root, "SHRINK.BIN");
    KTEST_EXPECT(reopened != nullptr);
    KTEST_EXPECT_EQ(reopened->size, 0u);
    KTEST_EXPECT_EQ(reopened->inode_id, 0u);

    vfs_close_vnode(reopened);
    free(pattern);
    free(readback);
    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_truncate_preserves_sparse_write_zero_semantics)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "SPARSE.BIN");
    KTEST_EXPECT(file != nullptr);

    uint8_t patch[32];
    for (uint32_t i = 0; i < sizeof(patch); i++)
        patch[i] = static_cast<uint8_t>(0x80 + i);
    KTEST_EXPECT_EQ(file->ops->write(file, patch, sizeof(patch), 5000, nullptr), sizeof(patch));

    uint8_t *readback = static_cast<uint8_t *>(malloc(9000));
    KTEST_EXPECT(readback != nullptr);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 5032, 0, nullptr), 5032);
    KTEST_EXPECT(bytes_are_zero(readback, 5000));
    KTEST_EXPECT(kstring::memcmp(readback + 5000, patch, sizeof(patch)) == 0);

    KTEST_EXPECT_EQ(file->ops->truncate(file, 9000), 0);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 9000, 0, nullptr), 9000);
    KTEST_EXPECT(bytes_are_zero(readback, 5000));
    KTEST_EXPECT(kstring::memcmp(readback + 5000, patch, sizeof(patch)) == 0);
    KTEST_EXPECT(bytes_are_zero(readback + 5032, 9000 - 5032));

    KTEST_EXPECT_EQ(file->ops->truncate(file, 1000), 0);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 1000, 0, nullptr), 1000);
    KTEST_EXPECT(bytes_are_zero(readback, 1000));
    for (uint32_t copy = 0; copy < 2; copy++) {
        KTEST_EXPECT(fat_entry(disk, copy, 3) >= 0x0FFFFFF8u);
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 4), 0u);
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 5), 0u);
    }

    free(readback);
    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_truncate_grow_failures_roll_back)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "ROLLBACK.BIN");
    KTEST_EXPECT(file != nullptr);
    uint8_t original = 0x5A;
    KTEST_EXPECT_EQ(file->ops->write(file, &original, 1, 0, nullptr), 1);
    KTEST_EXPECT_EQ(fs.next_free_cluster, 4u);
    KTEST_EXPECT_EQ(fs.free_cluster_count, 26u);

    // Leave exactly one free cluster. The three-cluster request allocates it
    // into a detached chain, then runs out and must release it again.
    for (uint32_t copy = 0; copy < 2; copy++) {
        for (uint32_t cluster = 5; cluster <= 28; cluster++)
            set_fat_entry(disk, copy, cluster, 0x0FFFFFFF);
    }
    fat32_cache_invalidate(&fs);
    KTEST_EXPECT_EQ(file->ops->truncate(file, 3 * 4096), -ENOSPC);
    KTEST_EXPECT_EQ(file->size, 1u);
    KTEST_EXPECT_EQ(file->inode_id, 3u);
    for (uint32_t copy = 0; copy < 2; copy++) {
        KTEST_EXPECT(fat_entry(disk, copy, 3) >= 0x0FFFFFF8u);
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 4), 0u);
    }
    KTEST_EXPECT_EQ(fs.next_free_cluster, 4u);
    KTEST_EXPECT_EQ(fs.free_cluster_count, 26u);

    // A data write error happens before the candidate becomes allocated.
    disk->fail_write_lba = ramdisk_cluster_lba(4);
    disk->fail_write_once = true;
    KTEST_EXPECT_EQ(file->ops->truncate(file, 8192), -EIO);
    KTEST_EXPECT_EQ(file->size, 1u);
    KTEST_EXPECT_EQ(fat_entry(disk, 0, 4), 0u);
    KTEST_EXPECT_EQ(fat_entry(disk, 1, 4), 0u);

    // A directory write error happens after the detached chain was linked.
    // Both the old FAT terminator and the old directory state must be restored.
    disk->fail_write_lba = ramdisk_cluster_lba(2);
    disk->fail_write_once = true;
    KTEST_EXPECT_EQ(file->ops->truncate(file, 8192), -EIO);
    KTEST_EXPECT_EQ(file->size, 1u);
    KTEST_EXPECT_EQ(file->inode_id, 3u);
    for (uint32_t copy = 0; copy < 2; copy++) {
        KTEST_EXPECT(fat_entry(disk, copy, 3) >= 0x0FFFFFF8u);
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 4), 0u);
    }
    KTEST_EXPECT_EQ(fs.next_free_cluster, 4u);
    KTEST_EXPECT_EQ(fs.free_cluster_count, 26u);

    uint8_t readback = 0;
    KTEST_EXPECT_EQ(file->ops->read(file, &readback, 1, 0, nullptr), 1);
    KTEST_EXPECT_EQ(readback, original);
    VNode *reopened = root->ops->lookup(root, "ROLLBACK.BIN");
    KTEST_EXPECT(reopened != nullptr);
    KTEST_EXPECT_EQ(reopened->size, 1u);
    KTEST_EXPECT_EQ(reopened->inode_id, 3u);

    vfs_close_vnode(reopened);
    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_truncate_shrink_write_failures_restore_file)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "WRITEFAIL.BIN");
    KTEST_EXPECT(file != nullptr);

    constexpr uint32_t old_size = 6000;
    uint8_t *pattern = static_cast<uint8_t *>(malloc(old_size));
    uint8_t *readback = static_cast<uint8_t *>(malloc(old_size));
    KTEST_EXPECT(pattern != nullptr && readback != nullptr);
    for (uint32_t i = 0; i < old_size; i++)
        pattern[i] = static_cast<uint8_t>(i * 5 + 7);
    KTEST_EXPECT_EQ(file->ops->write(file, pattern, old_size, 0, nullptr), old_size);

    // Failure zeroing the retained partial cluster leaves every old byte intact.
    disk->fail_write_lba = ramdisk_cluster_lba(4);
    disk->fail_write_once = true;
    KTEST_EXPECT_EQ(file->ops->truncate(file, 4500), -EIO);
    KTEST_EXPECT_EQ(file->size, old_size);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, old_size, 0, nullptr), old_size);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, old_size) == 0);

    // Failure detaching the trailing cluster rolls back the zeroed tail too.
    disk->fail_write_lba = RAMDISK_RESERVED;
    disk->fail_write_once = true;
    KTEST_EXPECT_EQ(file->ops->truncate(file, 1000), -EIO);
    KTEST_EXPECT_EQ(file->size, old_size);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, old_size, 0, nullptr), old_size);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, old_size) == 0);

    // Failure publishing the directory size restores both FAT links and data.
    disk->fail_write_lba = ramdisk_cluster_lba(2);
    disk->fail_write_once = true;
    KTEST_EXPECT_EQ(file->ops->truncate(file, 1000), -EIO);
    KTEST_EXPECT_EQ(file->size, old_size);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, old_size, 0, nullptr), old_size);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, old_size) == 0);

    // Finally fail the first free after a size-to-zero directory update. The
    // post-commit free journal must reconstruct the original two-cluster file.
    disk->fail_write_lba = RAMDISK_RESERVED;
    disk->fail_write_once = true;
    KTEST_EXPECT_EQ(file->ops->truncate(file, 0), -EIO);
    KTEST_EXPECT_EQ(file->size, old_size);
    KTEST_EXPECT_EQ(file->inode_id, 3u);
    KTEST_EXPECT_EQ(file->ops->read(file, readback, old_size, 0, nullptr), old_size);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, old_size) == 0);
    for (uint32_t copy = 0; copy < 2; copy++) {
        KTEST_EXPECT_EQ(fat_entry(disk, copy, 3), 4u);
        KTEST_EXPECT(fat_entry(disk, copy, 4) >= 0x0FFFFFF8u);
    }

    KTEST_EXPECT_EQ(file->ops->truncate(file, 0), 0);
    KTEST_EXPECT_EQ(file->size, 0u);
    KTEST_EXPECT_EQ(file->inode_id, 0u);

    free(pattern);
    free(readback);
    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_truncate_rejects_corrupt_chains_without_mutation)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "CORRUPT.BIN");
    KTEST_EXPECT(file != nullptr);
    uint8_t pattern[8192];
    for (uint32_t i = 0; i < sizeof(pattern); i++)
        pattern[i] = static_cast<uint8_t>(i * 3 + 1);
    KTEST_EXPECT_EQ(file->ops->write(file, pattern, sizeof(pattern), 0, nullptr), sizeof(pattern));

    for (uint32_t copy = 0; copy < 2; copy++)
        set_fat_entry(disk, copy, 3, 3); // self-cycle
    fat32_cache_invalidate(&fs);
    KTEST_EXPECT_EQ(file->ops->truncate(file, 4096), -EIO);
    KTEST_EXPECT_EQ(file->size, 8192u);

    for (uint32_t copy = 0; copy < 2; copy++)
        set_fat_entry(disk, copy, 3, 0); // free link in the middle of a file
    fat32_cache_invalidate(&fs);
    KTEST_EXPECT_EQ(file->ops->truncate(file, 0), -EIO);
    KTEST_EXPECT_EQ(file->size, 8192u);

    for (uint32_t copy = 0; copy < 2; copy++)
        set_fat_entry(disk, copy, 3, 0x0FFFFFFF); // EOF before the old size
    fat32_cache_invalidate(&fs);
    KTEST_EXPECT_EQ(file->ops->truncate(file, 4096), -EIO);
    KTEST_EXPECT_EQ(file->size, 8192u);
    KTEST_EXPECT(fat_entry(disk, 0, 4) >= 0x0FFFFFF8u); // not freed on rejection

    for (uint32_t copy = 0; copy < 2; copy++)
        set_fat_entry(disk, copy, 3, 4);
    fat32_cache_invalidate(&fs);
    KTEST_EXPECT_EQ(file->ops->truncate(file, 0), 0);
    KTEST_EXPECT_EQ(file->size, 0u);

    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_vfs_ftruncate_flushes_cache_before_resize)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "CACHED.BIN");
    KTEST_EXPECT(file != nullptr);
    File *open_file = file_create(file, O_RDWR);
    KTEST_EXPECT(open_file != nullptr);

    uint8_t *pattern = static_cast<uint8_t *>(malloc(6000));
    uint8_t *readback = static_cast<uint8_t *>(malloc(6000));
    KTEST_EXPECT(pattern != nullptr && readback != nullptr);
    for (uint32_t i = 0; i < 6000; i++)
        pattern[i] = static_cast<uint8_t>(i * 9 + 2);

    // These writes initially exist only in dirty cache pages. ftruncate must
    // write them back before it shrinks their backing cluster chain.
    KTEST_EXPECT_EQ(vfs_file_pwrite(open_file, pattern, 6000, 0), 6000);
    KTEST_EXPECT_EQ(vfs_file_truncate(open_file, 4500), 0);
    KTEST_EXPECT_EQ(file->size, 4500u);
    KTEST_EXPECT_EQ(vfs_file_pread(open_file, readback, 4500, 0), 4500);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, 4500) == 0);
    uint8_t byte = 0;
    KTEST_EXPECT_EQ(vfs_file_pread(open_file, &byte, 1, 4500), 0);
    KTEST_EXPECT(bytes_are_zero(ramdisk_cluster(disk, 4) + 4500 % 4096, 4096 - 4500 % 4096));

    // If writeback fails, truncation must not discard the dirty page or enter
    // the filesystem resize. A later retry flushes that same data and succeeds.
    uint8_t patch[100];
    kstring::memset(patch, 0xCC, sizeof(patch));
    KTEST_EXPECT_EQ(vfs_file_pwrite(open_file, patch, sizeof(patch), 4400), sizeof(patch));
    disk->fail_write_lba = ramdisk_cluster_lba(4);
    disk->fail_write_once = true;
    const int64_t failed_truncate = vfs_file_truncate(open_file, 1000);
    KTEST_EXPECT_EQ(failed_truncate, -EIO);
    KTEST_EXPECT_EQ(file->size, 4500u);
    KTEST_EXPECT_EQ(fat_entry(disk, 0, 3), 4u);
    KTEST_EXPECT_EQ(vfs_file_truncate(open_file, 1000), 0);
    KTEST_EXPECT_EQ(file->size, 1000u);
    KTEST_EXPECT_EQ(vfs_file_pread(open_file, readback, 1000, 0), 1000);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, 1000) == 0);
    KTEST_EXPECT(bytes_are_zero(ramdisk_cluster(disk, 3) + 1000, 4096 - 1000));

    free(pattern);
    free(readback);
    file_release(open_file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

KTEST(fat32_sequential_reads_reuse_cluster_cursor)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "CURSOR.BIN");
    KTEST_EXPECT(file != nullptr);
    constexpr size_t bytes = 3 * 4096;
    uint8_t *pattern = static_cast<uint8_t *>(malloc(bytes));
    uint8_t *readback = static_cast<uint8_t *>(malloc(4096));
    KTEST_EXPECT(pattern != nullptr && readback != nullptr);
    if (!pattern || !readback) {
        free(pattern);
        free(readback);
        vfs_close_vnode(file);
        vfs_close_vnode(root);
        ramdisk_destroy(disk);
        return;
    }
    for (size_t i = 0; i < bytes; i++)
        pattern[i] = static_cast<uint8_t>(i * 11 + 7);
    KTEST_EXPECT_EQ(file->ops->write(file, pattern, bytes, 0, nullptr), static_cast<int64_t>(bytes));

    KTEST_EXPECT_EQ(file->ops->read(file, readback, 4096, 0, nullptr), 4096);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, 4096) == 0);

    // The first link lookup loads its FAT sector and the data block. Later
    // links in the same sector are cache hits and need only the data block.
    fat32_cache_invalidate(&fs);
    uint64_t reads_before = disk->reads;
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 4096, 4096, nullptr), 4096);
    KTEST_EXPECT_EQ(disk->reads, reads_before + 9);
    KTEST_EXPECT(kstring::memcmp(readback, pattern + 4096, 4096) == 0);

    reads_before = disk->reads;
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 4096, 8192, nullptr), 4096);
    KTEST_EXPECT_EQ(disk->reads, reads_before + 8);
    KTEST_EXPECT(kstring::memcmp(readback, pattern + 8192, 4096) == 0);

    // A backward seek resets the cursor without changing the data contract.
    reads_before = disk->reads;
    KTEST_EXPECT_EQ(file->ops->read(file, readback, 4096, 0, nullptr), 4096);
    KTEST_EXPECT_EQ(disk->reads, reads_before + 8);
    KTEST_EXPECT(kstring::memcmp(readback, pattern, 4096) == 0);

    free(pattern);
    free(readback);
    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}

// Attribute changes are stored in the directory entry, which every fresh
// lookup reads back: times at FAT's two-second resolution, and read-only as
// the only mode FAT keeps besides the default. A write's modification time is
// stored when the file is closed.
KTEST(fat32_setattr_stores_times_and_read_only)
{
    RamDisk *disk = ramdisk_create();
    KTEST_EXPECT(disk != nullptr);
    if (!disk)
        return;

    FAT32Filesystem fs = {};
    KTEST_EXPECT(fat32_init(&disk->dev, &fs));
    VNode *root = fat32_get_root(&fs);
    KTEST_EXPECT(root != nullptr);
    VNode *file = create_ramdisk_file(root, "ATTRIB.BIN");
    KTEST_EXPECT(file != nullptr);
    if (!root || !file) {
        vfs_close_vnode(file);
        vfs_close_vnode(root);
        ramdisk_destroy(disk);
        return;
    }

    // A new entry is stamped with the time of its creation. FAT keeps the
    // access time as a date, so it is the midnight of that day.
    KTEST_EXPECT(file->mtime > 0);
    KTEST_EXPECT_EQ(file->mtime, file->ctime);
    KTEST_EXPECT(file->atime <= file->mtime && file->mtime - file->atime < 86400);

    // 2000-01-01T00:00:00Z, and a day later.
    constexpr int64_t day = 946684800;
    VfsAttrs attrs = {0, day, day + 86400};
    KTEST_EXPECT_EQ(file->ops->setattr(file, &attrs, VFS_ATTR_ATIME | VFS_ATTR_MTIME), 0);
    KTEST_EXPECT_EQ(file->mtime, day + 86400);
    KTEST_EXPECT_EQ(file->atime, day);

    VNode *reopened = root->ops->lookup(root, "ATTRIB.BIN");
    KTEST_EXPECT(reopened != nullptr);
    if (!reopened) {
        vfs_close_vnode(file);
        vfs_close_vnode(root);
        ramdisk_destroy(disk);
        return;
    }
    KTEST_EXPECT_EQ(reopened->mtime, day + 86400);
    KTEST_EXPECT_EQ(reopened->atime, day);
    KTEST_EXPECT_EQ(reopened->mode & 07777u, 0755u);

    // An odd second is kept at the resolution of the entry.
    attrs.mtime = day + 86401;
    KTEST_EXPECT_EQ(reopened->ops->setattr(reopened, &attrs, VFS_ATTR_MTIME), 0);
    KTEST_EXPECT_EQ(reopened->mtime, day + 86400);
    // Omitting the access time leaves it alone.
    attrs.atime = day + 3600;
    KTEST_EXPECT_EQ(reopened->ops->setattr(reopened, &attrs, VFS_ATTR_MTIME), 0);
    KTEST_EXPECT_EQ(reopened->atime, day);

    // Read-only is the other mode FAT keeps; nothing else can be held.
    attrs = {0555, 0, 0};
    KTEST_EXPECT_EQ(reopened->ops->setattr(reopened, &attrs, VFS_ATTR_MODE), 0);
    KTEST_EXPECT_EQ(reopened->mode & 07777u, 0555u);
    VNode *again = root->ops->lookup(root, "ATTRIB.BIN");
    KTEST_EXPECT(again != nullptr);
    if (again) {
        KTEST_EXPECT_EQ(again->mode & 07777u, 0555u);
        attrs.mode = 0644;
        KTEST_EXPECT_EQ(again->ops->setattr(again, &attrs, VFS_ATTR_MODE), -EPERM);
        attrs.mode = 0777;
        KTEST_EXPECT_EQ(again->ops->setattr(again, &attrs, VFS_ATTR_MODE), -EPERM);
        attrs.mode = 0755;
        KTEST_EXPECT_EQ(again->ops->setattr(again, &attrs, VFS_ATTR_MODE), 0);
        KTEST_EXPECT_EQ(again->mode & 07777u, 0755u);

        // A write's modification time is pending until the file is closed.
        attrs.mtime = day + 86400;
        KTEST_EXPECT_EQ(again->ops->setattr(again, &attrs, VFS_ATTR_MTIME), 0);
        KTEST_EXPECT_EQ(again->ops->write(again, "abc", 3, 0, nullptr), 3);
        KTEST_EXPECT(again->mtime > day + 86401);
        const int64_t written = again->mtime;
        again->ops->close(again);
        VNode *settled = root->ops->lookup(root, "ATTRIB.BIN");
        KTEST_EXPECT(settled != nullptr);
        if (settled) {
            KTEST_EXPECT(settled->mtime >= written - 2 && settled->mtime <= written);
            vfs_close_vnode(settled);
        }
    }

    // The root directory has no entry to store into.
    attrs = {0755, 0, 0};
    KTEST_EXPECT_EQ(root->ops->setattr(root, &attrs, VFS_ATTR_MODE), -EPERM);

    vfs_close_vnode(reopened);
    vfs_close_vnode(file);
    vfs_close_vnode(root);
    ramdisk_destroy(disk);
}
