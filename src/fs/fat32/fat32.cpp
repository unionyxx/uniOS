#include <kernel/debug.h>
#include <kernel/fs/fat32.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/syscall.h>
#include <libk/kstring.h>
#include <uapi/dirent.h>
#include <uapi/errno.h>
#include <uapi/timeutil.h>

namespace {

struct [[gnu::packed]] FAT32BootSector
{
    uint8_t jmp[3];
    char oem_name[8];
    uint16_t bytes_per_sector;
    uint8_t sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t fat_count;
    uint16_t dir_entries;
    uint16_t total_sectors_16;
    uint8_t media_desc;
    uint16_t sectors_per_fat_16;
    uint16_t sectors_per_track;
    uint16_t heads;
    uint32_t hidden_sectors;
    uint32_t total_sectors_32;
    uint32_t sectors_per_fat_32;
    uint16_t ext_flags;
    uint16_t fs_version;
    uint32_t root_cluster;
    uint16_t fsinfo_sector;
    uint16_t backup_boot_sector;
    uint8_t reserved0[12];
    uint8_t drive_number;
    uint8_t reserved1;
    uint8_t boot_signature;
    uint32_t volume_id;
    char volume_label[11];
    char fs_type[8];
} __attribute__((packed));

struct [[gnu::packed]] FAT32DirEntry
{
    uint8_t name[11];
    uint8_t attr;
    uint8_t nt_res;
    uint8_t crt_time_tenth;
    uint16_t crt_time;
    uint16_t crt_date;
    uint16_t lst_acc_date;
    uint16_t cluster_high;
    uint16_t wrt_time;
    uint16_t wrt_date;
    uint16_t cluster_low;
    uint32_t size;
};

struct [[gnu::packed]] FAT32LFNEntry
{
    uint8_t ord;
    uint16_t name1[5];
    uint8_t attr;
    uint8_t type;
    uint8_t checksum;
    uint16_t name2[6];
    uint16_t first_cluster_low;
    uint16_t name3[2];
};

struct FAT32Node
{
    FAT32Filesystem *fs;
    uint32_t dir_cluster;
    uint32_t entry_start_index;
    uint32_t entry_count;
    uint64_t read_cluster_index;
    uint32_t read_cluster;
    bool write_time_pending; // a write's modification time is not stored yet
};

struct DirChain
{
    FAT32Filesystem *fs;
    uint32_t dir_cluster;
    uint32_t cluster_count;
    uint32_t cluster_size;
    uint32_t entries_per_cluster;
    uint32_t total_entries;
    uint32_t *clusters;
    uint8_t *data;
};

struct DirRecord
{
    char name[256];
    uint8_t short_name[11];
    uint8_t attr;
    bool is_dir;
    uint32_t cluster;
    uint32_t size;
    uint16_t write_time;
    uint16_t write_date;
    uint16_t access_date;
    uint8_t create_time_tenth;
    uint16_t create_time;
    uint16_t create_date;
    uint32_t entry_start_index;
    uint32_t entry_count;
};

static constexpr uint8_t FAT_ATTR_READ_ONLY = 0x01;
static constexpr uint8_t FAT_ATTR_HIDDEN = 0x02;
static constexpr uint8_t FAT_ATTR_SYSTEM = 0x04;
static constexpr uint8_t FAT_ATTR_VOLUME_ID = 0x08;
static constexpr uint8_t FAT_ATTR_DIRECTORY = 0x10;
static constexpr uint8_t FAT_ATTR_ARCHIVE = 0x20;
// uniOS uses the two reserved FAT attribute bits to describe links. LFN slots
// are recognized by their exact attribute value, so these bits cannot make a
// short entry look like part of a long name.
static constexpr uint8_t FAT_ATTR_HARD_LINK = 0x40;
static constexpr uint8_t FAT_ATTR_SYMLINK = 0x80;
static constexpr uint8_t FAT_ATTR_LFN = 0x0F;

// ---- timestamps -------------------------------------------------------------
// FAT stores a date and a time with two-second resolution for the years 1980
// to 2107. uniOS keeps UTC in them, and a field that was never written reads
// back as the epoch.

static uint16_t fat_encode_date(int64_t seconds)
{
    int64_t year;
    unsigned month, day, hour, minute, second;
    timeutil_civil_from_epoch(seconds < 0 ? 0 : seconds, &year, &month, &day, &hour, &minute, &second);
    if (year < 1980)
        return (1u << 5) | 1u; // 1980-01-01
    if (year > 2107)
        return ((2107 - 1980) << 9) | (12u << 5) | 31u;
    return static_cast<uint16_t>(((year - 1980) << 9) | (month << 5) | day);
}

static uint16_t fat_encode_time(int64_t seconds)
{
    int64_t year;
    unsigned month, day, hour, minute, second;
    timeutil_civil_from_epoch(seconds < 0 ? 0 : seconds, &year, &month, &day, &hour, &minute, &second);
    return static_cast<uint16_t>((hour << 11) | (minute << 5) | (second / 2));
}

// Midnight of a FAT date, or 0 when the field is empty or not a date.
static int64_t fat_decode_date(uint16_t date)
{
    const int64_t year = 1980 + (date >> 9);
    const unsigned month = (date >> 5) & 15u;
    const unsigned day = date & 31u;
    if (date == 0 || month < 1 || month > 12 || day < 1 || day > 31)
        return 0;
    return timeutil_epoch_from_civil(year, month, day, 0, 0, 0);
}

static int64_t fat_decode_datetime(uint16_t date, uint16_t time)
{
    const int64_t midnight = fat_decode_date(date);
    if (midnight == 0)
        return 0;
    return midnight + (time >> 11) * 3600 + ((time >> 5) & 63u) * 60 + (time & 31u) * 2;
}

static constexpr uint32_t FAT_CLUSTER_EOF = 0x0FFFFFF8;
static constexpr uint32_t FAT32_FSINFO_LEAD_SIGNATURE = 0x41615252;
static constexpr uint32_t FAT32_FSINFO_STRUCT_SIGNATURE = 0x61417272;
static constexpr uint32_t FAT32_FSINFO_TRAIL_SIGNATURE = 0xAA550000;
static constexpr uint32_t FAT32_FSINFO_UNKNOWN = 0xFFFFFFFF;

static inline char ascii_upper(char c)
{
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

static inline bool ascii_equal_ci(char a, char b)
{
    return ascii_upper(a) == ascii_upper(b);
}

static bool name_equal_ci(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    for (; *a && *b; a++, b++) {
        if (!ascii_equal_ci(*a, *b))
            return false;
    }
    return *a == '\0' && *b == '\0';
}

static void trim_label(char *out)
{
    size_t len = kstring::strlen(out);
    while (len > 0 && out[len - 1] == ' ') {
        out[len - 1] = '\0';
        len--;
    }
}

static uint64_t cluster_to_lba(FAT32Filesystem *fs, uint32_t cluster)
{
    uint64_t data_start = fs->reserved_sectors + (fs->fat_count * fs->sectors_per_fat);
    return data_start + (uint64_t)(cluster - 2) * fs->sectors_per_cluster;
}

// Cluster numbers live in [2, cluster_count + 2). Corrupt media (and real
// USB sticks do arrive corrupt) can encode anything; treating out-of-range
// values as EOF stops walks from indexing past the FAT or past the device.
static inline bool fat_cluster_valid(const FAT32Filesystem *fs, uint32_t cluster)
{
    return cluster >= 2 && cluster < fs->cluster_count + 2;
}

static bool fat32_cache_load(FAT32Filesystem *fs, uint64_t sector)
{
    if (fs->fat_cache_valid && fs->fat_cache_sector == sector)
        return true;
    if (!fs->fat_cache_data) {
        fs->fat_cache_data = static_cast<uint8_t *>(malloc(fs->bytes_per_sector));
        if (!fs->fat_cache_data)
            return false;
    }
    if (fs->dev->read_blocks(fs->dev, sector, 1, fs->fat_cache_data) != 1) {
        fs->fat_cache_valid = false;
        return false;
    }
    fs->fat_cache_sector = sector;
    fs->fat_cache_valid = true;
    return true;
}

static int fat32_read_entry(FAT32Filesystem *fs, uint32_t cluster, uint32_t *value)
{
    if (!fs || !fs->dev || !value || !fat_cluster_valid(fs, cluster))
        return -EIO;

    const uint32_t fat_offset = cluster * 4;
    const uint64_t fat_sector = fs->reserved_sectors + (fat_offset / fs->bytes_per_sector);
    const uint32_t entry_offset = fat_offset % fs->bytes_per_sector;
    if (!fat32_cache_load(fs, fat_sector))
        return -EIO;
    *value = (*reinterpret_cast<uint32_t *>(fs->fat_cache_data + entry_offset)) & 0x0FFFFFFF;
    return 0;
}

static uint32_t fat_next_cluster(FAT32Filesystem *fs, uint32_t cluster)
{
    uint32_t result = 0x0FFFFFFF;
    if (fat32_read_entry(fs, cluster, &result) != 0)
        return 0x0FFFFFFF;
    return result;
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static void write_le32(uint8_t *data, uint32_t value)
{
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
    data[2] = (uint8_t)(value >> 16);
    data[3] = (uint8_t)(value >> 24);
}

static bool fat32_fsinfo_valid(const uint8_t *sector)
{
    return sector && read_le32(sector + 0) == FAT32_FSINFO_LEAD_SIGNATURE &&
           read_le32(sector + 484) == FAT32_FSINFO_STRUCT_SIGNATURE &&
           read_le32(sector + 508) == FAT32_FSINFO_TRAIL_SIGNATURE;
}

static void fat32_load_fsinfo(FAT32Filesystem *fs)
{
    if (!fs || fs->fsinfo_sector == 0 || fs->fsinfo_sector >= fs->reserved_sectors)
        return;

    uint8_t *sector_buf = static_cast<uint8_t *>(malloc(fs->bytes_per_sector));
    if (!sector_buf)
        return;

    if (fs->dev->read_blocks(fs->dev, fs->fsinfo_sector, 1, sector_buf) >= 0 && fat32_fsinfo_valid(sector_buf)) {
        uint32_t free_count = read_le32(sector_buf + 488);
        uint32_t next_free = read_le32(sector_buf + 492);
        if (free_count <= fs->cluster_count)
            fs->free_cluster_count = free_count;
        if (next_free >= 2 && next_free < fs->cluster_count + 2)
            fs->next_free_cluster = next_free;
    }

    free(sector_buf);
}

// Writes the in-memory free-space state back to the FSInfo sector. Called
// lazily from the filesystem sync path; cluster allocation/free only marks
// the state dirty instead of paying a sector read-modify-write (and device
// cache flush) on every single cluster.
static void fat32_flush_fsinfo(FAT32Filesystem *fs)
{
    if (!fs || !fs->fsinfo_dirty)
        return;
    fs->fsinfo_dirty = false;
    if (fs->fsinfo_sector == 0 || fs->fsinfo_sector >= fs->reserved_sectors)
        return;

    uint8_t *sector_buf = static_cast<uint8_t *>(malloc(fs->bytes_per_sector));
    if (!sector_buf)
        return;

    if (fs->dev->read_blocks(fs->dev, fs->fsinfo_sector, 1, sector_buf) >= 0 && fat32_fsinfo_valid(sector_buf)) {
        write_le32(sector_buf + 488, fs->free_cluster_count);
        write_le32(sector_buf + 492, fs->next_free_cluster);
        if (fs->dev->write_blocks(fs->dev, fs->fsinfo_sector, 1, sector_buf) < 0)
            fs->fsinfo_dirty = true; // keep the state for the next sync attempt
    }

    free(sector_buf);
}

static int fat32_write_entry_checked(FAT32Filesystem *fs, uint32_t cluster, uint32_t value)
{
    if (!fs || !fs->dev || !fat_cluster_valid(fs, cluster))
        return -EIO;

    const uint32_t fat_offset = cluster * 4;
    const uint64_t first_sector = fs->reserved_sectors + (fat_offset / fs->bytes_per_sector);
    const uint32_t entry_offset = fat_offset % fs->bytes_per_sector;
    if (!fat32_cache_load(fs, first_sector))
        return -EIO;
    uint32_t *cached_entry = reinterpret_cast<uint32_t *>(fs->fat_cache_data + entry_offset);
    *cached_entry = (*cached_entry & 0xF0000000) | (value & 0x0FFFFFFF);

    uint8_t *sector_buf = nullptr;
    int result = 0;
    for (uint32_t fat_num = 0; fat_num < fs->fat_count; fat_num++) {
        const uint64_t sector =
            fs->reserved_sectors + (fat_num * fs->sectors_per_fat) + (fat_offset / fs->bytes_per_sector);
        if (fat_num == 0) {
            if (fs->dev->write_blocks(fs->dev, sector, 1, fs->fat_cache_data) != 1) {
                result = -EIO;
                break;
            }
            continue;
        }
        if (!sector_buf) {
            sector_buf = static_cast<uint8_t *>(malloc(fs->bytes_per_sector));
            if (!sector_buf) {
                result = -ENOMEM;
                break;
            }
        }
        if (fs->dev->read_blocks(fs->dev, sector, 1, sector_buf) != 1) {
            result = -EIO;
            break;
        }
        const uint32_t existing = *reinterpret_cast<uint32_t *>(sector_buf + entry_offset);
        *reinterpret_cast<uint32_t *>(sector_buf + entry_offset) = (existing & 0xF0000000) | (value & 0x0FFFFFFF);
        if (fs->dev->write_blocks(fs->dev, sector, 1, sector_buf) != 1) {
            result = -EIO;
            break;
        }
    }

    free(sector_buf);
    if (result != 0)
        fs->fat_cache_valid = false;
    return result;
}

static void fat32_write_entry(FAT32Filesystem *fs, uint32_t cluster, uint32_t value)
{
    fat32_write_entry_checked(fs, cluster, value);
}

static void fat32_free_chain(FAT32Filesystem *fs, uint32_t cluster);

// Allocates and zeroes one cluster. If last_cluster is nonzero, its old FAT
// value is restored when linking fails; the new cluster itself is released on
// every failure path. Callers building a temporary chain can therefore unwind
// the rest without inheriting a half-linked candidate.
static int fat32_allocate_cluster_checked(FAT32Filesystem *fs, uint32_t last_cluster, uint32_t *out_cluster)
{
    if (!fs || !out_cluster || fs->cluster_count == 0)
        return -ENOSPC;

    uint32_t start = fs->next_free_cluster;
    if (start < 2 || start >= fs->cluster_count + 2)
        start = 2;

    const uint32_t cluster_size = fs->bytes_per_sector * fs->sectors_per_cluster;
    uint8_t *zero = static_cast<uint8_t *>(malloc(cluster_size));
    if (!zero)
        return -ENOMEM;
    kstring::zero_memory(zero, cluster_size);

    int result = -ENOSPC;
    for (uint32_t attempt = 0; attempt < fs->cluster_count; attempt++) {
        uint32_t cluster = start + attempt;
        if (cluster >= fs->cluster_count + 2)
            cluster = 2 + (cluster - (fs->cluster_count + 2));

        uint32_t entry = 0;
        result = fat32_read_entry(fs, cluster, &entry);
        if (result != 0)
            break;
        if (entry != 0)
            continue;

        // Zero the free cluster before making it reachable through the FAT.
        // A failed data write therefore needs no allocation-state rollback.
        if (fs->dev->write_blocks(fs->dev, cluster_to_lba(fs, cluster), fs->sectors_per_cluster, zero) !=
            fs->sectors_per_cluster) {
            result = -EIO;
            break;
        }

        uint32_t old_last = FAT_CLUSTER_EOF;
        if (last_cluster != 0) {
            result = fat32_read_entry(fs, last_cluster, &old_last);
            if (result != 0)
                break;
        }

        result = fat32_write_entry_checked(fs, cluster, 0x0FFFFFFF);
        if (result != 0) {
            fat32_write_entry_checked(fs, cluster, 0);
            break;
        }
        if (last_cluster != 0) {
            result = fat32_write_entry_checked(fs, last_cluster, cluster);
            if (result != 0) {
                fat32_write_entry_checked(fs, last_cluster, old_last);
                fat32_write_entry_checked(fs, cluster, 0);
                break;
            }
        }

        fs->next_free_cluster = cluster + 1;
        if (fs->next_free_cluster >= fs->cluster_count + 2)
            fs->next_free_cluster = 2;
        if (fs->free_cluster_count != FAT32_FSINFO_UNKNOWN && fs->free_cluster_count > 0)
            fs->free_cluster_count--;
        fs->fsinfo_dirty = true;
        *out_cluster = cluster;
        free(zero);
        return 0;
    }

    free(zero);
    // A complete scan with no free entry leaves the last successful FAT read
    // in result; that is exhaustion, not a successful allocation.
    if (result == 0)
        result = -ENOSPC;
    return result;
}

static uint32_t fat32_allocate_cluster(FAT32Filesystem *fs, uint32_t last_cluster)
{
    uint32_t cluster = 0x0FFFFFFF;
    if (fat32_allocate_cluster_checked(fs, last_cluster, &cluster) != 0)
        return 0x0FFFFFFF;
    return cluster;
}

static void fat32_free_chain(FAT32Filesystem *fs, uint32_t cluster)
{
    uint32_t first_freed = 0;
    uint32_t freed_count = 0;
    // Bounded by the number of real clusters: a cyclic FAT chain on corrupt
    // media would otherwise spin forever (each hop is a disk read).
    const uint32_t max_hops = fs->cluster_count + 1;
    while (fat_cluster_valid(fs, cluster) && cluster < FAT_CLUSTER_EOF && freed_count < max_hops) {
        uint32_t next = fat_next_cluster(fs, cluster);
        fat32_write_entry(fs, cluster, 0);
        if (first_freed == 0 || cluster < first_freed)
            first_freed = cluster;
        freed_count++;
        cluster = next;
    }
    if (first_freed != 0)
        fs->next_free_cluster = first_freed;
    if (fs->free_cluster_count != FAT32_FSINFO_UNKNOWN)
        fs->free_cluster_count += freed_count;
    if (freed_count != 0)
        fs->fsinfo_dirty = true;
}

static bool dir_chain_load(FAT32Filesystem *fs, uint32_t dir_cluster, DirChain *out)
{
    if (!fs || !out || dir_cluster < 2)
        return false;

    *out = {};
    out->fs = fs;
    out->dir_cluster = dir_cluster;
    out->cluster_size = fs->bytes_per_sector * fs->sectors_per_cluster;
    out->entries_per_cluster = out->cluster_size / sizeof(FAT32DirEntry);

    if (!fat_cluster_valid(fs, dir_cluster))
        return false;

    uint32_t cluster = dir_cluster;
    uint32_t cluster_count = 0;
    const uint32_t max_hops = fs->cluster_count + 1; // cyclic-chain guard
    while (fat_cluster_valid(fs, cluster) && cluster < FAT_CLUSTER_EOF && cluster_count < max_hops) {
        cluster_count++;
        uint32_t next = fat_next_cluster(fs, cluster);
        if (next >= FAT_CLUSTER_EOF)
            break;
        cluster = next;
    }
    if (cluster_count == 0)
        return false;

    out->clusters = static_cast<uint32_t *>(malloc(sizeof(uint32_t) * cluster_count));
    out->data = static_cast<uint8_t *>(malloc((size_t)out->cluster_size * cluster_count));
    if (!out->clusters || !out->data) {
        free(out->clusters);
        free(out->data);
        return false;
    }

    cluster = dir_cluster;
    uint32_t loaded = 0;
    for (uint32_t i = 0; i < cluster_count; i++) {
        if (!fat_cluster_valid(fs, cluster))
            break;
        out->clusters[i] = cluster;
        if (fs->dev->read_blocks(fs->dev, cluster_to_lba(fs, cluster), fs->sectors_per_cluster,
                                 out->data + i * out->cluster_size) != fs->sectors_per_cluster) {
            free(out->clusters);
            free(out->data);
            return false;
        }
        loaded++;
        uint32_t next = fat_next_cluster(fs, cluster);
        if (next >= FAT_CLUSTER_EOF)
            break;
        cluster = next;
    }
    if (loaded == 0) {
        free(out->clusters);
        free(out->data);
        return false;
    }

    // Save exactly what was loaded: a chain that ends earlier on the second
    // walk must not write never-read buffer memory to disk.
    out->cluster_count = loaded;
    out->total_entries = loaded * out->entries_per_cluster;
    return true;
}

static void dir_chain_free(DirChain *chain)
{
    if (!chain)
        return;
    free(chain->clusters);
    free(chain->data);
    *chain = {};
}

static FAT32DirEntry *dir_chain_entry(DirChain *chain, uint32_t entry_index)
{
    if (!chain || entry_index >= chain->total_entries)
        return nullptr;
    return reinterpret_cast<FAT32DirEntry *>(chain->data + entry_index * sizeof(FAT32DirEntry));
}

static bool dir_chain_save(DirChain *chain)
{
    if (!chain || !chain->fs)
        return false;
    for (uint32_t i = 0; i < chain->cluster_count; i++) {
        if (chain->fs->dev->write_blocks(chain->fs->dev, cluster_to_lba(chain->fs, chain->clusters[i]),
                                         chain->fs->sectors_per_cluster,
                                         chain->data + i * chain->cluster_size) != chain->fs->sectors_per_cluster) {
            return false;
        }
    }
    return true;
}

static bool dir_chain_extend(DirChain *chain, uint32_t required_entries)
{
    if (!chain)
        return false;
    while (chain->total_entries < required_entries) {
        uint32_t last_cluster = chain->clusters[chain->cluster_count - 1];
        uint32_t new_cluster = fat32_allocate_cluster(chain->fs, last_cluster);
        if (new_cluster >= FAT_CLUSTER_EOF)
            return false;

        // Grow one buffer at a time and assign immediately: if the second
        // realloc fails, the first result must not leak or dangle.
        uint32_t *new_clusters =
            static_cast<uint32_t *>(realloc(chain->clusters, sizeof(uint32_t) * (chain->cluster_count + 1)));
        if (!new_clusters)
            return false;
        chain->clusters = new_clusters;

        uint8_t *new_data =
            static_cast<uint8_t *>(realloc(chain->data, (size_t)chain->cluster_size * (chain->cluster_count + 1)));
        if (!new_data)
            return false;
        chain->data = new_data;

        chain->clusters[chain->cluster_count] = new_cluster;
        kstring::zero_memory(chain->data + chain->cluster_size * chain->cluster_count, chain->cluster_size);
        chain->cluster_count++;
        chain->total_entries = chain->cluster_count * chain->entries_per_cluster;
    }
    return true;
}

// Marks a run of directory slots deleted, refusing out-of-range indices.
// Corrupt LFN bookkeeping used to make callers dereference nullptr here.
static bool dir_mark_deleted(DirChain *chain, uint32_t start_index, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        FAT32DirEntry *entry = dir_chain_entry(chain, start_index + i);
        if (!entry)
            return false;
        entry->name[0] = 0xE5;
    }
    return true;
}

static uint32_t dir_record_cluster(const FAT32DirEntry *entry)
{
    return ((uint32_t)entry->cluster_high << 16) | entry->cluster_low;
}

static void short_name_to_string(const uint8_t short_name[11], char *out, size_t out_size)
{
    size_t pos = 0;
    for (int i = 0; i < 8 && pos + 1 < out_size; i++) {
        if (short_name[i] == ' ')
            break;
        out[pos++] = (char)short_name[i];
    }
    if (short_name[8] != ' ' && pos + 2 < out_size) {
        out[pos++] = '.';
        for (int i = 8; i < 11 && pos + 1 < out_size; i++) {
            if (short_name[i] == ' ')
                break;
            out[pos++] = (char)short_name[i];
        }
    }
    out[pos] = '\0';
}

static uint8_t lfn_checksum(const uint8_t short_name[11])
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++)
        sum = ((sum & 1) ? 0x80 : 0) + (sum >> 1) + short_name[i];
    return sum;
}

static void lfn_copy_name_part(const FAT32LFNEntry *lfn, uint16_t *dst)
{
    for (int i = 0; i < 5; i++)
        dst[i] = lfn->name1[i];
    for (int i = 0; i < 6; i++)
        dst[5 + i] = lfn->name2[i];
    for (int i = 0; i < 2; i++)
        dst[11 + i] = lfn->name3[i];
}

static int utf16_to_utf8(const uint16_t *src, int len, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return -1;
    size_t pos = 0;
    for (int i = 0; i < len; i++) {
        uint16_t cp = src[i];
        if (cp == 0 || cp == 0xFFFF)
            break;
        if (cp >= 0xD800 && cp <= 0xDFFF)
            return -1;
        if (cp < 0x80) {
            if (pos + 1 >= out_size)
                return -1;
            out[pos++] = (char)cp;
        } else if (cp < 0x800) {
            if (pos + 2 >= out_size)
                return -1;
            out[pos++] = (char)(0xC0 | (cp >> 6));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        } else {
            if (pos + 3 >= out_size)
                return -1;
            out[pos++] = (char)(0xE0 | (cp >> 12));
            out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[pos] = '\0';
    return (int)pos;
}

static int utf8_to_utf16_bmp(const char *src, uint16_t *out, int max_units)
{
    int count = 0;
    while (*src) {
        if (count >= max_units)
            return -1;
        uint8_t c = (uint8_t)*src++;
        if (c < 0x80) {
            out[count++] = c;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            uint8_t c2 = (uint8_t)*src++;
            if ((c2 & 0xC0) != 0x80)
                return -1;
            out[count++] = (uint16_t)(((c & 0x1F) << 6) | (c2 & 0x3F));
            continue;
        }
        if ((c & 0xF0) == 0xE0) {
            uint8_t c2 = (uint8_t)*src++;
            uint8_t c3 = (uint8_t)*src++;
            if ((c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80)
                return -1;
            uint16_t cp = (uint16_t)(((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F));
            if (cp >= 0xD800 && cp <= 0xDFFF)
                return -1;
            out[count++] = cp;
            continue;
        }
        return -1;
    }
    return count;
}

static bool dir_scan_record(DirChain *chain, uint32_t *cursor, DirRecord *out)
{
    uint16_t lfn_utf16[260];
    uint32_t lfn_slots = 0;
    uint8_t lfn_sum = 0;
    bool have_lfn = false;

    while (*cursor < chain->total_entries) {
        FAT32DirEntry *entry = dir_chain_entry(chain, *cursor);
        if (!entry)
            return false;

        if (entry->name[0] == 0)
            return false;

        if (entry->name[0] == 0xE5) {
            have_lfn = false;
            lfn_slots = 0;
            (*cursor)++;
            continue;
        }

        if (entry->attr == FAT_ATTR_LFN) {
            auto *lfn = reinterpret_cast<FAT32LFNEntry *>(entry);
            uint8_t ord = (uint8_t)(lfn->ord & 0x1F);
            if ((lfn->ord & 0x40) != 0) {
                have_lfn = true;
                lfn_slots = ord;
                lfn_sum = lfn->checksum;
                for (uint32_t i = 0; i < 260; i++)
                    lfn_utf16[i] = 0xFFFF;
            }
            if (have_lfn && ord > 0 && ord <= 20) {
                uint16_t part[13];
                lfn_copy_name_part(lfn, part);
                uint32_t base = (ord - 1) * 13;
                for (uint32_t i = 0; i < 13 && base + i < 260; i++)
                    lfn_utf16[base + i] = part[i];
            }
            (*cursor)++;
            continue;
        }

        if ((entry->attr & FAT_ATTR_VOLUME_ID) != 0) {
            have_lfn = false;
            lfn_slots = 0;
            (*cursor)++;
            continue;
        }

        out->attr = entry->attr;
        out->is_dir = (entry->attr & FAT_ATTR_DIRECTORY) != 0;
        out->cluster = dir_record_cluster(entry);
        out->size = entry->size;
        out->write_time = entry->wrt_time;
        out->write_date = entry->wrt_date;
        out->access_date = entry->lst_acc_date;
        out->create_time_tenth = entry->crt_time_tenth;
        out->create_time = entry->crt_time;
        out->create_date = entry->crt_date;
        kstring::memcpy(out->short_name, entry->name, 11);
        out->entry_count = have_lfn ? (lfn_slots + 1) : 1;
        // A corrupt LFN ord can claim more preceding slots than exist; do not
        // let the start index wrap around the 32-bit boundary.
        if (*cursor + 1 >= out->entry_count) {
            out->entry_start_index = *cursor + 1 - out->entry_count;
        } else {
            out->entry_count = 1;
            out->entry_start_index = *cursor;
        }

        if (have_lfn && lfn_sum == lfn_checksum(entry->name)) {
            if (utf16_to_utf8(lfn_utf16, (int)(lfn_slots * 13), out->name, sizeof(out->name)) < 0)
                short_name_to_string(entry->name, out->name, sizeof(out->name));
        } else {
            short_name_to_string(entry->name, out->name, sizeof(out->name));
        }

        (*cursor)++;
        return true;
    }

    return false;
}

static bool dir_find_record(DirChain *chain, const char *name, DirRecord *out)
{
    uint32_t cursor = 0;
    DirRecord record = {};
    while (dir_scan_record(chain, &cursor, &record)) {
        if (name_equal_ci(record.name, name)) {
            if (out)
                *out = record;
            return true;
        }
    }
    return false;
}

static bool short_name_used(DirChain *chain, const uint8_t short_name[11])
{
    uint32_t cursor = 0;
    DirRecord record = {};
    while (dir_scan_record(chain, &cursor, &record)) {
        if (kstring::memcmp(record.short_name, short_name, 11) == 0)
            return true;
    }
    return false;
}

static bool name_requires_lfn(const char *name)
{
    if (!name || name[0] == '\0')
        return true;
    bool saw_dot = false;
    int base_len = 0;
    int ext_len = 0;
    bool saw_lower = false;
    for (const char *p = name; *p; p++) {
        char c = *p;
        if (c == '.') {
            if (saw_dot)
                return true;
            saw_dot = true;
            continue;
        }
        bool allowed = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '$' || c == '%' || c == '\'' ||
                       c == '-' || c == '_' || c == '@' || c == '~' || c == '`' || c == '!' || c == '(' || c == ')' ||
                       c == '{' || c == '}' || c == '^' || c == '#' || c == '&';
        bool lower = (c >= 'a' && c <= 'z');
        if (lower)
            saw_lower = true;
        if (!allowed && !lower)
            return true;
        if (!saw_dot)
            base_len++;
        else
            ext_len++;
    }
    return saw_lower || base_len == 0 || base_len > 8 || ext_len > 3 || kstring::strcmp(name, ".") == 0 ||
           kstring::strcmp(name, "..") == 0;
}

static char sanitize_short_char(char c)
{
    c = ascii_upper(c);
    bool allowed = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    if (allowed)
        return c;
    switch (c) {
        case '$':
        case '%':
        case '\'':
        case '-':
        case '_':
        case '@':
        case '~':
        case '`':
        case '!':
        case '(':
        case ')':
        case '{':
        case '}':
        case '^':
        case '#':
        case '&':
            return c;
        default:
            return '_';
    }
}

static void format_short_name(const char *name, uint32_t suffix, uint8_t out[11])
{
    if (!name || !out)
        return;
    char base[9];
    char ext[4];
    int base_len = 0;
    int ext_len = 0;
    bool seen_dot = false;

    kstring::memset(base, 0, sizeof(base));
    kstring::memset(ext, 0, sizeof(ext));

    for (const char *p = name; *p; p++) {
        if (*p == '.') {
            seen_dot = true;
            continue;
        }
        if (!seen_dot) {
            if (base_len < 8)
                base[base_len++] = sanitize_short_char(*p);
        } else if (ext_len < 3) {
            ext[ext_len++] = sanitize_short_char(*p);
        }
    }

    kstring::memset(out, ' ', 11);
    if (base_len == 0)
        base[base_len++] = '_';

    if (suffix == 0) {
        for (int i = 0; i < base_len && i < 8; i++)
            out[i] = (uint8_t)base[i];
        for (int i = 0; i < ext_len && i < 3; i++)
            out[8 + i] = (uint8_t)ext[i];
        return;
    }

    char suffix_buf[8] = {0};
    kstring::itoa((int)suffix, suffix_buf, 10);
    size_t suffix_len = kstring::strlen(suffix_buf);
    int prefix_len = 8 - 1 - (int)suffix_len;
    if (prefix_len < 1)
        prefix_len = 1;

    for (int i = 0; i < prefix_len && i < base_len; i++)
        out[i] = (uint8_t)base[i];
    out[prefix_len] = '~';
    for (size_t i = 0; i < suffix_len && (prefix_len + 1 + (int)i) < 8; i++)
        out[prefix_len + 1 + i] = (uint8_t)suffix_buf[i];
    for (int i = 0; i < ext_len && i < 3; i++)
        out[8 + i] = (uint8_t)ext[i];
}

static void generate_short_name(DirChain *chain, const char *name, uint8_t out[11])
{
    format_short_name(name, 0, out);
    if (!short_name_used(chain, out) && !name_requires_lfn(name))
        return;

    for (uint32_t suffix = 1; suffix < 1000; suffix++) {
        uint8_t candidate[11];
        format_short_name(name, suffix, candidate);
        if (!short_name_used(chain, candidate)) {
            kstring::memcpy(out, candidate, 11);
            return;
        }
    }

    kstring::memcpy(out, "FILE    BIN", 11);
}

static int build_dir_entries(DirChain *chain, const char *name, uint8_t attr, uint32_t cluster, uint32_t size,
                             FAT32DirEntry *out_entries, int max_entries)
{
    if (!chain || !name || !out_entries || max_entries <= 0)
        return -1;

    kstring::zero_memory(out_entries, sizeof(FAT32DirEntry) * max_entries);
    uint8_t short_name[11];
    generate_short_name(chain, name, short_name);
    FAT32DirEntry short_entry = {};
    kstring::memcpy(short_entry.name, short_name, 11);
    short_entry.attr = attr;
    short_entry.cluster_low = (uint16_t)(cluster & 0xFFFF);
    short_entry.cluster_high = (uint16_t)((cluster >> 16) & 0xFFFF);
    short_entry.size = size;
    // A new entry carries the time of its creation as every one of its times.
    const int64_t now = vfs_now();
    short_entry.crt_time = fat_encode_time(now);
    short_entry.crt_date = fat_encode_date(now);
    short_entry.lst_acc_date = short_entry.crt_date;
    short_entry.wrt_time = short_entry.crt_time;
    short_entry.wrt_date = short_entry.crt_date;

    bool needs_lfn = name_requires_lfn(name);
    if (!needs_lfn) {
        out_entries[0] = short_entry;
        return 1;
    }
    int max_possible = max_entries;

    uint16_t utf16_name[260];
    int utf16_len = utf8_to_utf16_bmp(name, utf16_name, 255);
    if (utf16_len < 0)
        return -1;
    int lfn_count = (utf16_len + 12) / 13;
    if (lfn_count + 1 > max_possible)
        return -1;

    for (int i = 0; i < max_possible; i++)
        out_entries[i] = {};
    FAT32DirEntry *short_slot = &out_entries[lfn_count];
    *short_slot = short_entry;
    uint8_t checksum = lfn_checksum(short_name);
    for (int entry_idx = 0; entry_idx < lfn_count; entry_idx++) {
        auto *lfn = reinterpret_cast<FAT32LFNEntry *>(&out_entries[entry_idx]);
        int ord = lfn_count - entry_idx;
        lfn->ord = (uint8_t)ord;
        if (entry_idx == 0)
            lfn->ord |= 0x40;
        lfn->attr = FAT_ATTR_LFN;
        lfn->type = 0;
        lfn->checksum = checksum;
        lfn->first_cluster_low = 0;

        int base = (ord - 1) * 13;
        uint16_t chars[13];
        for (int i = 0; i < 13; i++)
            chars[i] = 0xFFFF;
        for (int i = 0; i < 13; i++) {
            int idx = base + i;
            if (idx < utf16_len)
                chars[i] = utf16_name[idx];
            else if (idx == utf16_len)
                chars[i] = 0;
        }
        for (int i = 0; i < 5; i++)
            lfn->name1[i] = chars[i];
        for (int i = 0; i < 6; i++)
            lfn->name2[i] = chars[5 + i];
        for (int i = 0; i < 2; i++)
            lfn->name3[i] = chars[11 + i];
    }
    return lfn_count + 1;
}

static void dir_copy_record_times(FAT32DirEntry *entry, const DirRecord &record)
{
    entry->crt_time_tenth = record.create_time_tenth;
    entry->crt_time = record.create_time;
    entry->crt_date = record.create_date;
    entry->lst_acc_date = record.access_date;
    entry->wrt_time = record.write_time;
    entry->wrt_date = record.write_date;
}

static bool dir_find_free_range(DirChain *chain, uint32_t needed_entries, uint32_t *out_index)
{
    uint32_t run_start = 0;
    uint32_t run = 0;
    for (uint32_t i = 0; i < chain->total_entries; i++) {
        FAT32DirEntry *entry = dir_chain_entry(chain, i);
        if (!entry)
            break;
        if (entry->name[0] == 0 || entry->name[0] == 0xE5) {
            if (run == 0)
                run_start = i;
            run++;
            if (run >= needed_entries) {
                *out_index = run_start;
                return true;
            }
            continue;
        }
        run = 0;
    }

    uint32_t old_entries = chain->total_entries;
    if (!dir_chain_extend(chain, chain->total_entries + needed_entries))
        return false;
    *out_index = old_entries;
    return true;
}

using FAT32EntryMutator = void (*)(FAT32DirEntry *entry, void *ctx);

struct FAT32HardLink
{
    uint32_t dir_cluster;
    uint32_t entry_index;
    FAT32DirEntry original;
};

struct FAT32HardLinkWalk
{
    FAT32Filesystem *fs;
    uint32_t first_cluster;
    bool collect;
    FAT32HardLink *links;
    size_t link_count;
    size_t link_capacity;
    uint64_t matches;
    uint32_t *visited;
    size_t visited_count;
    size_t visited_capacity;
};

static int fat32_walk_append_cluster(uint32_t **items, size_t *count, size_t *capacity, uint32_t cluster)
{
    if (*count == *capacity) {
        size_t new_capacity = *capacity ? *capacity * 2 : 16;
        if (new_capacity <= *capacity || new_capacity > SIZE_MAX / sizeof(uint32_t))
            return -ENOMEM;
        auto *grown = static_cast<uint32_t *>(realloc(*items, new_capacity * sizeof(uint32_t)));
        if (!grown)
            return -ENOMEM;
        *items = grown;
        *capacity = new_capacity;
    }
    (*items)[(*count)++] = cluster;
    return 0;
}

static int fat32_walk_append_link(FAT32HardLinkWalk *walk, uint32_t dir_cluster, uint32_t entry_index,
                                  const FAT32DirEntry *entry)
{
    if (!walk->collect)
        return 0;
    if (walk->link_count == walk->link_capacity) {
        size_t new_capacity = walk->link_capacity ? walk->link_capacity * 2 : 8;
        if (new_capacity <= walk->link_capacity || new_capacity > SIZE_MAX / sizeof(FAT32HardLink))
            return -ENOMEM;
        auto *grown = static_cast<FAT32HardLink *>(realloc(walk->links, new_capacity * sizeof(FAT32HardLink)));
        if (!grown)
            return -ENOMEM;
        walk->links = grown;
        walk->link_capacity = new_capacity;
    }
    FAT32HardLink &link = walk->links[walk->link_count++];
    link.dir_cluster = dir_cluster;
    link.entry_index = entry_index;
    link.original = *entry;
    return 0;
}

// FAT has no inode table in which a link count or shared metadata can live.
// Find every marked alias of a first cluster by walking the directory tree.
// Visited clusters suppress corrupt directory cycles, and both the recursion
// depth and every allocation are checked. The filesystem lock must be held.
static int fat32_walk_hard_links(FAT32HardLinkWalk *walk, uint32_t dir_cluster, uint32_t depth)
{
    static constexpr uint32_t MAX_DEPTH = 64;
    if (!fat_cluster_valid(walk->fs, dir_cluster))
        return -EIO;
    for (size_t i = 0; i < walk->visited_count; i++) {
        if (walk->visited[i] == dir_cluster)
            return 0;
    }
    if (depth >= MAX_DEPTH)
        return -ELOOP;

    int result = fat32_walk_append_cluster(&walk->visited, &walk->visited_count, &walk->visited_capacity, dir_cluster);
    if (result != 0)
        return result;

    DirChain chain;
    if (!dir_chain_load(walk->fs, dir_cluster, &chain))
        return -EIO;

    uint32_t *children = nullptr;
    size_t child_count = 0;
    size_t child_capacity = 0;
    uint32_t cursor = 0;
    DirRecord record = {};
    result = 0;
    while (dir_scan_record(&chain, &cursor, &record)) {
        if (record.is_dir) {
            if (kstring::strcmp(record.name, ".") != 0 && kstring::strcmp(record.name, "..") != 0) {
                result = fat32_walk_append_cluster(&children, &child_count, &child_capacity, record.cluster);
                if (result != 0)
                    break;
            }
            continue;
        }

        if ((record.attr & (FAT_ATTR_HARD_LINK | FAT_ATTR_SYMLINK)) != FAT_ATTR_HARD_LINK ||
            record.cluster != walk->first_cluster) {
            continue;
        }
        if (walk->matches == UINT64_MAX) {
            result = -EIO;
            break;
        }
        walk->matches++;
        const uint32_t entry_index = record.entry_start_index + record.entry_count - 1;
        const FAT32DirEntry *entry = dir_chain_entry(&chain, entry_index);
        if (!entry) {
            result = -EIO;
            break;
        }
        result = fat32_walk_append_link(walk, dir_cluster, entry_index, entry);
        if (result != 0)
            break;
    }
    dir_chain_free(&chain);

    for (size_t i = 0; result == 0 && i < child_count; i++)
        result = fat32_walk_hard_links(walk, children[i], depth + 1);
    free(children);
    return result;
}

static void fat32_hard_link_walk_free(FAT32HardLinkWalk *walk)
{
    free(walk->links);
    free(walk->visited);
    walk->links = nullptr;
    walk->visited = nullptr;
    walk->link_count = walk->link_capacity = 0;
    walk->visited_count = walk->visited_capacity = 0;
}

static int fat32_find_hard_links(FAT32Filesystem *fs, uint32_t first_cluster, bool collect, FAT32HardLinkWalk *walk)
{
    *walk = {};
    walk->fs = fs;
    walk->first_cluster = first_cluster;
    walk->collect = collect;
    if (!fat_cluster_valid(fs, first_cluster))
        return -EIO;
    const int result = fat32_walk_hard_links(walk, fs->root_dir_cluster, 0);
    if (result != 0)
        fat32_hard_link_walk_free(walk);
    return result;
}

static bool fat32_mutate_link_group(FAT32Filesystem *fs, const FAT32HardLink *links, size_t first, size_t end,
                                    FAT32EntryMutator mutator, void *ctx, bool restore)
{
    DirChain chain;
    if (!dir_chain_load(fs, links[first].dir_cluster, &chain))
        return false;
    bool ok = true;
    for (size_t i = first; i < end; i++) {
        FAT32DirEntry *entry = dir_chain_entry(&chain, links[i].entry_index);
        if (!entry) {
            ok = false;
            break;
        }
        if (restore)
            *entry = links[i].original;
        else
            mutator(entry, ctx);
    }
    if (ok)
        ok = dir_chain_save(&chain);
    dir_chain_free(&chain);
    return ok;
}

static bool fat32_restore_link_groups(FAT32Filesystem *fs, const FAT32HardLink *links, size_t count)
{
    bool ok = true;
    size_t first = 0;
    while (first < count) {
        size_t end = first + 1;
        while (end < count && links[end].dir_cluster == links[first].dir_cluster)
            end++;
        if (!fat32_mutate_link_group(fs, links, first, end, nullptr, nullptr, true))
            ok = false;
        first = end;
    }
    return ok;
}

static bool fat32_update_hard_link_entries(FAT32Filesystem *fs, const FAT32Node *node_data, uint32_t first_cluster,
                                           FAT32EntryMutator mutator, void *ctx)
{
    FAT32HardLinkWalk walk;
    if (fat32_find_hard_links(fs, first_cluster, true, &walk) != 0)
        return false;

    bool found_source = false;
    for (size_t i = 0; i < walk.link_count; i++) {
        if (walk.links[i].dir_cluster == node_data->dir_cluster &&
            walk.links[i].entry_index == node_data->entry_start_index + node_data->entry_count - 1) {
            found_source = true;
            break;
        }
    }
    if (!found_source) {
        fat32_hard_link_walk_free(&walk);
        return false;
    }

    size_t first = 0;
    while (first < walk.link_count) {
        size_t end = first + 1;
        while (end < walk.link_count && walk.links[end].dir_cluster == walk.links[first].dir_cluster)
            end++;
        if (!fat32_mutate_link_group(fs, walk.links, first, end, mutator, ctx, false)) {
            // A short-directory write can fail after another alias was saved.
            // Restore every attempted alias, including the failing group, so a
            // transient error cannot leave different sizes or times on disk.
            fat32_restore_link_groups(fs, walk.links, end);
            fat32_hard_link_walk_free(&walk);
            return false;
        }
        first = end;
    }
    fat32_hard_link_walk_free(&walk);
    return true;
}

static bool dir_update_short_entry(FAT32Filesystem *fs, FAT32Node *node_data, FAT32EntryMutator mutator, void *ctx)
{
    if (!fs || !node_data || !mutator || node_data->entry_count == 0)
        return false;
    DirChain chain;
    if (!dir_chain_load(fs, node_data->dir_cluster, &chain))
        return false;
    FAT32DirEntry *entry = dir_chain_entry(&chain, node_data->entry_start_index + node_data->entry_count - 1);
    if (!entry) {
        dir_chain_free(&chain);
        return false;
    }

    const uint8_t attr = entry->attr;
    const uint32_t first_cluster = dir_record_cluster(entry);
    if ((attr & FAT_ATTR_DIRECTORY) == 0 && (attr & (FAT_ATTR_HARD_LINK | FAT_ATTR_SYMLINK)) == FAT_ATTR_HARD_LINK) {
        dir_chain_free(&chain);
        // Zero is not an identity: every hard-linked file, including an empty
        // one, must have storage before this path can update its aliases.
        return first_cluster != 0 && fat32_update_hard_link_entries(fs, node_data, first_cluster, mutator, ctx);
    }

    mutator(entry, ctx);
    const bool ok = dir_chain_save(&chain);
    dir_chain_free(&chain);
    return ok;
}

static int fat32_read_node_entry(FAT32Filesystem *fs, const FAT32Node *node_data, FAT32DirEntry *out)
{
    if (!fs || !node_data || !out || node_data->entry_count == 0)
        return -EIO;
    DirChain chain;
    if (!dir_chain_load(fs, node_data->dir_cluster, &chain))
        return -EIO;
    const FAT32DirEntry *entry = dir_chain_entry(&chain, node_data->entry_start_index + node_data->entry_count - 1);
    if (entry)
        *out = *entry;
    dir_chain_free(&chain);
    return entry ? 0 : -EIO;
}

// An already-open empty file can gain its first cluster when another path
// links to it. Adopt that on-disk identity before a subsequent write or resize
// instead of allocating a replacement chain and orphaning the linked one.
static int fat32_adopt_file_storage(VNode *node, FAT32Node *node_data)
{
    if (node->inode_id != 0)
        return 0;
    FAT32DirEntry entry;
    const int result = fat32_read_node_entry(node_data->fs, node_data, &entry);
    if (result != 0)
        return result;
    const uint32_t cluster = dir_record_cluster(&entry);
    if (cluster == 0)
        return 0;
    if (!fat_cluster_valid(node_data->fs, cluster))
        return -EIO;
    node->inode_id = cluster;
    node->size = entry.size;
    return 0;
}

static void set_entry_size(FAT32DirEntry *entry, void *ctx)
{
    entry->size = *static_cast<uint32_t *>(ctx);
}

static void set_entry_cluster(FAT32DirEntry *entry, void *ctx)
{
    uint32_t cluster = *static_cast<uint32_t *>(ctx);
    entry->cluster_low = (uint16_t)(cluster & 0xFFFF);
    entry->cluster_high = (uint16_t)((cluster >> 16) & 0xFFFF);
}

struct FAT32FileChain
{
    uint32_t *clusters;
    uint32_t count;
};

struct FAT32FileState
{
    uint32_t cluster;
    uint32_t size;
};

static void set_entry_file_state(FAT32DirEntry *entry, void *ctx)
{
    const auto *state = static_cast<const FAT32FileState *>(ctx);
    entry->cluster_low = static_cast<uint16_t>(state->cluster & 0xFFFF);
    entry->cluster_high = static_cast<uint16_t>((state->cluster >> 16) & 0xFFFF);
    entry->size = state->size;
}

static int fat32_update_file_state(FAT32Filesystem *fs, FAT32Node *node_data, uint32_t cluster, uint32_t size)
{
    FAT32FileState state = {cluster, size};
    return dir_update_short_entry(fs, node_data, set_entry_file_state, &state) ? 0 : -EIO;
}

// Loads and validates a complete file chain before truncate changes anything.
// In particular, a free/reserved/out-of-range link is corruption, not EOF, and
// a cycle is rejected after at most cluster_count unique hops.
static int fat32_load_file_chain(FAT32Filesystem *fs, uint32_t first, FAT32FileChain *out)
{
    *out = {};
    if (first == 0)
        return 0;
    if (!fat_cluster_valid(fs, first))
        return -EIO;

    uint32_t count = 0;
    uint32_t cluster = first;
    while (true) {
        if (!fat_cluster_valid(fs, cluster) || count == fs->cluster_count)
            return -EIO;
        count++;
        uint32_t next = 0;
        const int result = fat32_read_entry(fs, cluster, &next);
        if (result != 0)
            return result;
        if (next >= FAT_CLUSTER_EOF)
            break;
        if (!fat_cluster_valid(fs, next))
            return -EIO;
        cluster = next;
    }

    out->clusters = static_cast<uint32_t *>(malloc(sizeof(uint32_t) * count));
    if (!out->clusters)
        return -ENOMEM;

    cluster = first;
    for (uint32_t i = 0; i < count; i++) {
        if (!fat_cluster_valid(fs, cluster)) {
            free(out->clusters);
            *out = {};
            return -EIO;
        }
        out->clusters[i] = cluster;
        uint32_t next = 0;
        const int result = fat32_read_entry(fs, cluster, &next);
        if (result != 0) {
            free(out->clusters);
            *out = {};
            return result;
        }
        if ((i + 1 == count && next < FAT_CLUSTER_EOF) ||
            (i + 1 < count && (next >= FAT_CLUSTER_EOF || !fat_cluster_valid(fs, next)))) {
            free(out->clusters);
            *out = {};
            return -EIO;
        }
        cluster = next;
    }
    out->count = count;
    return 0;
}

// Frees a temporary chain during an already-failing grow. The caller restores
// the in-memory FSInfo snapshot afterwards; media errors during this cleanup
// cannot replace the original error or make the half-grown file visible.
static void fat32_release_temporary_chain(FAT32Filesystem *fs, uint32_t first)
{
    uint32_t cluster = first;
    uint32_t hops = 0;
    while (fat_cluster_valid(fs, cluster) && hops++ < fs->cluster_count) {
        uint32_t next = 0;
        if (fat32_read_entry(fs, cluster, &next) != 0)
            return;
        if (fat32_write_entry_checked(fs, cluster, 0) != 0)
            return;
        if (next < FAT_CLUSTER_EOF && !fat_cluster_valid(fs, next))
            return;
        cluster = next;
    }
}

// Zero every part of the extension that lies in already allocated clusters.
// Normally this is just the old partial last cluster, but doing the whole range
// also handles allocated-empty and over-allocated files without exposing stale
// slack bytes. New clusters are zeroed by the allocator before they are linked.
static int fat32_zero_growth_in_chain(FAT32Filesystem *fs, const FAT32FileChain &chain, uint64_t old_size,
                                      uint64_t new_size)
{
    const uint32_t cluster_size = fs->bytes_per_sector * fs->sectors_per_cluster;
    const uint64_t new_count = new_size / cluster_size + (new_size % cluster_size != 0);
    const uint64_t first = old_size / cluster_size;
    const uint64_t end = new_count < chain.count ? new_count : chain.count;
    if (first >= end)
        return 0;

    uint8_t *data = static_cast<uint8_t *>(malloc(cluster_size));
    if (!data)
        return -ENOMEM;

    int result = 0;
    for (uint64_t i = first; i < end; i++) {
        const uint32_t offset = i == first ? static_cast<uint32_t>(old_size % cluster_size) : 0;
        if (offset != 0 && fs->dev->read_blocks(fs->dev, cluster_to_lba(fs, chain.clusters[i]), fs->sectors_per_cluster,
                                                data) != fs->sectors_per_cluster) {
            result = -EIO;
            break;
        }
        kstring::zero_memory(data + offset, cluster_size - offset);
        if (fs->dev->write_blocks(fs->dev, cluster_to_lba(fs, chain.clusters[i]), fs->sectors_per_cluster, data) !=
            fs->sectors_per_cluster) {
            result = -EIO;
            break;
        }
    }

    free(data);
    return result;
}

static int fat32_truncate_grow(VNode *node, FAT32Node *node_data, const FAT32FileChain &chain, uint64_t size)
{
    FAT32Filesystem *fs = node_data->fs;
    const uint32_t cluster_size = fs->bytes_per_sector * fs->sectors_per_cluster;
    const uint32_t new_count = static_cast<uint32_t>(size / cluster_size + (size % cluster_size != 0));
    const uint32_t old_first = static_cast<uint32_t>(node->inode_id);
    const uint32_t old_size = static_cast<uint32_t>(node->size);

    int result = fat32_zero_growth_in_chain(fs, chain, node->size, size);
    if (result != 0)
        return result;

    const uint32_t saved_next_free = fs->next_free_cluster;
    const uint32_t saved_free_count = fs->free_cluster_count;
    const bool saved_fsinfo_dirty = fs->fsinfo_dirty;

    // Build new storage as a detached chain. Neither the file's directory
    // entry nor its existing last FAT link points at it until every cluster
    // has been allocated and zeroed successfully.
    uint32_t new_first = 0;
    uint32_t new_last = 0;
    uint32_t allocated = 0;
    while (chain.count + allocated < new_count) {
        uint32_t cluster = 0;
        result = fat32_allocate_cluster_checked(fs, new_last, &cluster);
        if (result != 0)
            break;
        if (new_first == 0)
            new_first = cluster;
        new_last = cluster;
        allocated++;
    }

    bool linked = false;
    if (result == 0 && chain.count != 0 && new_first != 0) {
        result = fat32_write_entry_checked(fs, chain.clusters[chain.count - 1], new_first);
        if (result == 0) {
            linked = true;
        } else {
            fat32_write_entry_checked(fs, chain.clusters[chain.count - 1], FAT_CLUSTER_EOF);
        }
    }

    const uint32_t first = chain.count != 0 ? chain.clusters[0] : new_first;
    if (result == 0) {
        result = fat32_update_file_state(fs, node_data, first, static_cast<uint32_t>(size));
        if (result != 0) {
            // A device may report an error after accepting a write. Restore
            // the old visible state as well as detaching the new clusters.
            fat32_update_file_state(fs, node_data, old_first, old_size);
            if (linked) {
                fat32_write_entry_checked(fs, chain.clusters[chain.count - 1], FAT_CLUSTER_EOF);
                linked = false;
            }
        }
    }

    if (result == 0) {
        node->inode_id = first;
        node->size = size;
        return 0;
    }

    if (linked)
        fat32_write_entry_checked(fs, chain.clusters[chain.count - 1], FAT_CLUSTER_EOF);
    if (new_first != 0)
        fat32_release_temporary_chain(fs, new_first);
    fs->next_free_cluster = saved_next_free;
    fs->free_cluster_count = saved_free_count;
    fs->fsinfo_dirty = saved_fsinfo_dirty;
    return result;
}

static int fat32_truncate_shrink(VNode *node, FAT32Node *node_data, const FAT32FileChain &chain, uint64_t size)
{
    FAT32Filesystem *fs = node_data->fs;
    const uint32_t old_first = static_cast<uint32_t>(node->inode_id);
    const uint32_t old_size = static_cast<uint32_t>(node->size);

    // A hard-linked empty file still needs a nonzero identity shared by every
    // alias. Keep one allocated cluster when shrinking it to zero; ordinary
    // empty files retain the usual FAT representation of cluster zero.
    bool keep_first = false;
    if (size == 0 && chain.count != 0) {
        FAT32DirEntry entry;
        const int attr_result = fat32_read_node_entry(fs, node_data, &entry);
        if (attr_result != 0)
            return attr_result;
        keep_first = (entry.attr & FAT_ATTR_DIRECTORY) == 0 &&
                     (entry.attr & (FAT_ATTR_HARD_LINK | FAT_ATTR_SYMLINK)) == FAT_ATTR_HARD_LINK;
    }

    // A zero-first-cluster file is the FAT32 representation of an unallocated
    // file. Treat any nonzero logical size as an all-zero sparse prefix: a
    // shrink changes only its directory size and cannot free storage.
    if (chain.count == 0) {
        const int result = fat32_update_file_state(fs, node_data, 0, static_cast<uint32_t>(size));
        if (result == 0) {
            node->size = size;
        } else {
            fat32_update_file_state(fs, node_data, old_first, old_size);
        }
        return result;
    }

    const uint32_t cluster_size = fs->bytes_per_sector * fs->sectors_per_cluster;
    const uint32_t new_count = keep_first ? 1 : static_cast<uint32_t>(size / cluster_size + (size % cluster_size != 0));
    const uint32_t tail_offset = static_cast<uint32_t>(size % cluster_size);
    uint8_t *tail_original = nullptr;
    uint8_t *tail_zeroed = nullptr;
    uint32_t tail_cluster = 0;
    int result = 0;

    // Preserve the retained partial cluster both for correct failure rollback
    // and so bytes before the new EOF survive the zeroing write.
    if (tail_offset != 0) {
        tail_cluster = chain.clusters[new_count - 1];
        tail_original = static_cast<uint8_t *>(malloc(cluster_size));
        tail_zeroed = static_cast<uint8_t *>(malloc(cluster_size));
        if (!tail_original || !tail_zeroed) {
            free(tail_original);
            free(tail_zeroed);
            return -ENOMEM;
        }
        if (fs->dev->read_blocks(fs->dev, cluster_to_lba(fs, tail_cluster), fs->sectors_per_cluster, tail_original) !=
            fs->sectors_per_cluster) {
            free(tail_original);
            free(tail_zeroed);
            return -EIO;
        }
        kstring::memcpy(tail_zeroed, tail_original, cluster_size);
        kstring::zero_memory(tail_zeroed + tail_offset, cluster_size - tail_offset);
        result = fs->dev->write_blocks(fs->dev, cluster_to_lba(fs, tail_cluster), fs->sectors_per_cluster,
                                       tail_zeroed) == fs->sectors_per_cluster
                     ? 0
                     : -EIO;
        if (result != 0) {
            fs->dev->write_blocks(fs->dev, cluster_to_lba(fs, tail_cluster), fs->sectors_per_cluster, tail_original);
            free(tail_original);
            free(tail_zeroed);
            return result;
        }
    }

    // Detach whole trailing clusters before publishing the smaller directory
    // size. With new_count == 0, clearing the directory first-cluster field is
    // itself the detach operation.
    const bool detached = new_count != 0 && new_count < chain.count;
    if (detached) {
        result = fat32_write_entry_checked(fs, chain.clusters[new_count - 1], FAT_CLUSTER_EOF);
        if (result != 0) {
            fat32_write_entry_checked(fs, chain.clusters[new_count - 1], chain.clusters[new_count]);
            if (tail_original) {
                fs->dev->write_blocks(fs->dev, cluster_to_lba(fs, tail_cluster), fs->sectors_per_cluster,
                                      tail_original);
            }
            free(tail_original);
            free(tail_zeroed);
            return result;
        }
    }

    const uint32_t new_first = new_count != 0 ? chain.clusters[0] : 0;
    result = fat32_update_file_state(fs, node_data, new_first, static_cast<uint32_t>(size));
    if (result != 0) {
        fat32_update_file_state(fs, node_data, old_first, old_size);
        if (detached)
            fat32_write_entry_checked(fs, chain.clusters[new_count - 1], chain.clusters[new_count]);
        if (tail_original) {
            fs->dev->write_blocks(fs->dev, cluster_to_lba(fs, tail_cluster), fs->sectors_per_cluster, tail_original);
        }
        free(tail_original);
        free(tail_zeroed);
        return result;
    }

    // The chain array is also the rollback journal: if any free fails, every
    // original link can be reconstructed before restoring the old file size.
    for (uint32_t i = new_count; i < chain.count; i++) {
        result = fat32_write_entry_checked(fs, chain.clusters[i], 0);
        if (result == 0)
            continue;

        for (uint32_t j = new_count; j < chain.count; j++) {
            const uint32_t next = j + 1 < chain.count ? chain.clusters[j + 1] : FAT_CLUSTER_EOF;
            fat32_write_entry_checked(fs, chain.clusters[j], next);
        }
        if (detached)
            fat32_write_entry_checked(fs, chain.clusters[new_count - 1], chain.clusters[new_count]);
        fat32_update_file_state(fs, node_data, old_first, old_size);
        if (tail_original) {
            fs->dev->write_blocks(fs->dev, cluster_to_lba(fs, tail_cluster), fs->sectors_per_cluster, tail_original);
        }
        free(tail_original);
        free(tail_zeroed);
        return result;
    }

    const uint32_t freed = chain.count - new_count;
    if (freed != 0) {
        uint32_t first_freed = chain.clusters[new_count];
        for (uint32_t i = new_count + 1; i < chain.count; i++) {
            if (chain.clusters[i] < first_freed)
                first_freed = chain.clusters[i];
        }
        fs->next_free_cluster = first_freed;
        if (fs->free_cluster_count != FAT32_FSINFO_UNKNOWN)
            fs->free_cluster_count += freed;
        fs->fsinfo_dirty = true;
    }

    node->inode_id = new_first;
    node->size = size;
    free(tail_original);
    free(tail_zeroed);
    return 0;
}

static int fat32_vfs_truncate(VNode *node, uint64_t size)
{
    if (!node || node->is_dir)
        return -EISDIR;
    if (size > UINT32_MAX)
        return -EFBIG;
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (!node_data || !node_data->fs || node->size > UINT32_MAX)
        return -EIO;
    FAT32Filesystem *fs = node_data->fs;

    spinlock_acquire(&fs->lock);
    node_data->read_cluster_index = UINT64_MAX;
    node_data->read_cluster = 0;
    const int storage_result = fat32_adopt_file_storage(node, node_data);
    if (storage_result != 0) {
        spinlock_release(&fs->lock);
        return storage_result;
    }
    if (size == node->size) {
        spinlock_release(&fs->lock);
        return 0;
    }

    FAT32FileChain chain = {};
    int result = fat32_load_file_chain(fs, static_cast<uint32_t>(node->inode_id), &chain);
    if (result == 0 && node->inode_id != 0) {
        const uint32_t cluster_size = fs->bytes_per_sector * fs->sectors_per_cluster;
        const uint64_t old_count = node->size / cluster_size + (node->size % cluster_size != 0);
        if (chain.count < old_count)
            result = -EIO; // the chain ends before the old logical EOF
    }

    if (result == 0) {
        result = size > node->size ? fat32_truncate_grow(node, node_data, chain, size)
                                   : fat32_truncate_shrink(node, node_data, chain, size);
    }

    free(chain.clusters);
    if (result == 0) {
        node->mtime = vfs_now();
        node_data->write_time_pending = true;
    }
    spinlock_release(&fs->lock);
    return result;
}

// ---- stored attributes ------------------------------------------------------

static void set_entry_write_time(FAT32DirEntry *entry, void *ctx)
{
    const int64_t *when = static_cast<const int64_t *>(ctx);
    entry->wrt_time = fat_encode_time(*when);
    entry->wrt_date = fat_encode_date(*when);
    entry->lst_acc_date = entry->wrt_date;
}

static void set_entry_times(FAT32DirEntry *entry, void *ctx)
{
    const VfsAttrs *attrs = static_cast<const VfsAttrs *>(ctx);
    entry->wrt_time = fat_encode_time(attrs->mtime);
    entry->wrt_date = fat_encode_date(attrs->mtime);
    entry->lst_acc_date = fat_encode_date(attrs->atime);
}

static void set_entry_read_only(FAT32DirEntry *entry, void *ctx)
{
    if (*static_cast<const bool *>(ctx))
        entry->attr |= FAT_ATTR_READ_ONLY;
    else
        entry->attr &= static_cast<uint8_t>(~FAT_ATTR_READ_ONLY);
}

// Stores the modification time a write left pending. The filesystem lock is
// held, and the root directory has no entry to store into.
static void fat32_store_write_time(VNode *node, FAT32Node *node_data)
{
    if (!node_data->write_time_pending || node_data->entry_count == 0)
        return;
    int64_t now = vfs_now();
    if (!dir_update_short_entry(node_data->fs, node_data, set_entry_write_time, &now))
        return;
    node_data->write_time_pending = false;
    node->mtime = now;
}

static int fat32_vfs_setattr(VNode *node, const VfsAttrs *attrs, uint32_t mask)
{
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (!node_data || !node_data->fs)
        return -EIO;
    // The root directory has no directory entry.
    if (node_data->entry_count == 0)
        return -EPERM;

    int result = 0;
    spinlock_acquire(&node_data->fs->lock);
    if (mask & VFS_ATTR_MODE) {
        // FAT keeps one permission fact per entry, whether it is read-only,
        // which this driver reports as 0555 against 0755. Any other mode
        // cannot be represented, so it is refused instead of reduced.
        const uint32_t wanted = attrs->mode;
        const uint32_t current = node->mode & 07777u;
        if (wanted != 0555u && wanted != 0755u) {
            result = -EPERM;
        } else if (wanted != current) {
            bool read_only = wanted == 0555u;
            if (dir_update_short_entry(node_data->fs, node_data, set_entry_read_only, &read_only)) {
                node->mode = (node->mode & S_IFMT) | wanted;
                fat32_store_write_time(node, node_data);
            } else {
                result = -EIO;
            }
        }
    }
    if (result == 0 && (mask & (VFS_ATTR_ATIME | VFS_ATTR_MTIME))) {
        // FAT holds none of a negative time: one is stored as the epoch.
        VfsAttrs stored = {0, attrs->atime < 0 ? 0 : attrs->atime, attrs->mtime < 0 ? 0 : attrs->mtime};
        if (dir_update_short_entry(node_data->fs, node_data, set_entry_times, &stored)) {
            // Report the time as it is stored, in FAT's two-second resolution.
            node->mtime = fat_decode_datetime(fat_encode_date(stored.mtime), fat_encode_time(stored.mtime));
            node->atime = fat_decode_date(fat_encode_date(stored.atime));
            if (mask & VFS_ATTR_MTIME)
                node_data->write_time_pending = false;
        } else {
            result = -EIO;
        }
    }
    spinlock_release(&node_data->fs->lock);
    return result;
}

static void fat32_vfs_close(VNode *node)
{
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (node_data && node_data->fs) {
        spinlock_acquire(&node_data->fs->lock);
        fat32_store_write_time(node, node_data);
        spinlock_release(&node_data->fs->lock);
    }
    free(node->fs_data);
    node->fs_data = nullptr;
}

// Stores a pending modification time and the lazily tracked FSInfo state.
// Device cache commits are handled by the block layer during vfs_sync.
static int fat32_vfs_sync(VNode *node)
{
    if (!node)
        return -1;
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (!node_data || !node_data->fs)
        return -1;
    FAT32Filesystem *fs = node_data->fs;

    spinlock_acquire(&fs->lock);
    fat32_store_write_time(node, node_data);
    fat32_flush_fsinfo(fs);
    spinlock_release(&fs->lock);
    return 0;
}

static int64_t fat32_vfs_read(VNode *node, void *buf, uint64_t size, uint64_t offset, File *)
{
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (!node_data)
        return -EIO;
    FAT32Filesystem *fs = node_data->fs;
    if (!fs || offset >= node->size || node->inode_id == 0)
        return 0;

    spinlock_acquire(&fs->lock);
    uint64_t to_read = (size < node->size - offset) ? size : (node->size - offset);
    uint32_t cluster_size = fs->bytes_per_sector * fs->sectors_per_cluster;
    const uint64_t skip = offset / cluster_size;
    uint32_t cluster = (uint32_t)node->inode_id;
    uint64_t cluster_index = 0;
    if (node_data->read_cluster_index <= skip && node_data->read_cluster_index != UINT64_MAX &&
        fat_cluster_valid(fs, node_data->read_cluster) && node_data->read_cluster < FAT_CLUSTER_EOF) {
        cluster = node_data->read_cluster;
        cluster_index = node_data->read_cluster_index;
    }

    // Continue near the previous positioned read when possible. Corrupt or
    // cyclic chains still terminate at the filesystem's cluster count.
    uint64_t chain_steps = 0;
    while (cluster_index < skip) {
        cluster = fat_next_cluster(fs, cluster);
        cluster_index++;
        if (cluster >= FAT_CLUSTER_EOF || ++chain_steps > fs->cluster_count) {
            spinlock_release(&fs->lock);
            return -1;
        }
    }

    static constexpr uint32_t MAX_READ_IO_BYTES = 64 * 1024;
    const uint64_t io_bytes = (to_read + cluster_size < MAX_READ_IO_BYTES) ? to_read + cluster_size : MAX_READ_IO_BYTES;
    const uint32_t run_capacity = static_cast<uint32_t>((io_bytes + cluster_size - 1) / cluster_size);
    uint8_t *cluster_buf = static_cast<uint8_t *>(malloc(run_capacity * cluster_size));
    if (!cluster_buf) {
        spinlock_release(&fs->lock);
        return -1;
    }
    uint8_t *out = static_cast<uint8_t *>(buf);
    uint64_t bytes_read = 0;
    uint64_t cluster_offset = offset % cluster_size;

    while (bytes_read < to_read && fat_cluster_valid(fs, cluster) && cluster < FAT_CLUSTER_EOF &&
           chain_steps <= fs->cluster_count) {
        const uint64_t remaining = to_read - bytes_read;
        const uint32_t needed = static_cast<uint32_t>((remaining + cluster_offset + cluster_size - 1) / cluster_size);
        const uint32_t run_limit = needed < run_capacity ? needed : run_capacity;
        uint32_t run = 1;
        uint32_t next_cluster = cluster;
        while (run < run_limit) {
            next_cluster = fat_next_cluster(fs, cluster + run - 1);
            if (next_cluster != cluster + run)
                break;
            run++;
        }

        if (fs->dev->read_blocks(fs->dev, cluster_to_lba(fs, cluster), run * fs->sectors_per_cluster, cluster_buf) < 0)
            break;
        uint64_t chunk = run * cluster_size - cluster_offset;
        if (chunk > remaining)
            chunk = remaining;
        kstring::memcpy(out + bytes_read, cluster_buf + cluster_offset, chunk);
        bytes_read += chunk;
        cluster_offset = 0;
        cluster += run - 1;
        cluster_index += run - 1;
        chain_steps += run;
        if (bytes_read < to_read) {
            if (run < run_limit)
                cluster = next_cluster;
            else
                cluster++;
            cluster_index++;
        }
    }

    node_data->read_cluster_index = cluster_index;
    node_data->read_cluster = cluster;
    free(cluster_buf);
    spinlock_release(&fs->lock);
    return (int64_t)bytes_read;
}

static int64_t fat32_vfs_write(VNode *node, const void *buf, uint64_t size, uint64_t offset, File *)
{
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (!node_data)
        return -EIO;
    FAT32Filesystem *fs = node_data->fs;
    if (!fs || size == 0)
        return 0;
    spinlock_acquire(&fs->lock);
    node_data->read_cluster_index = UINT64_MAX;
    node_data->read_cluster = 0;
    const uint32_t sector_size = fs->bytes_per_sector;
    const uint32_t cluster_size = sector_size * fs->sectors_per_cluster;
    if (fat32_adopt_file_storage(node, node_data) != 0) {
        spinlock_release(&fs->lock);
        return -1;
    }
    uint32_t cluster = (uint32_t)node->inode_id;

    if (cluster == 0) {
        cluster = fat32_allocate_cluster(fs, 0);
        if (cluster >= FAT_CLUSTER_EOF) {
            spinlock_release(&fs->lock);
            return -1;
        }
        node->inode_id = cluster;
        dir_update_short_entry(fs, node_data, set_entry_cluster, &cluster);
    }

    // Walk the chain to the cluster containing `offset`, allocating as needed.
    // Bounded by the cluster count so a cyclic chain on corrupt media cannot
    // spin forever.
    uint32_t cluster_index = offset / cluster_size;
    bool walk_failed = false;
    for (uint32_t i = 0; i < cluster_index; i++) {
        uint32_t next = fat_next_cluster(fs, cluster);
        if (next >= FAT_CLUSTER_EOF) {
            next = fat32_allocate_cluster(fs, cluster);
            if (next >= FAT_CLUSTER_EOF) {
                walk_failed = true;
                break;
            }
        }
        cluster = next;
        if (i > fs->cluster_count) {
            walk_failed = true;
            break;
        }
    }
    if (walk_failed) {
        spinlock_release(&fs->lock);
        return -1;
    }

    const uint8_t *src = static_cast<const uint8_t *>(buf);
    uint64_t bytes_written = 0;
    uint8_t *sector_buf = nullptr; // lazily allocated for partial-sector RMW

    while (bytes_written < size) {
        const uint64_t prev_written = bytes_written;
        const uint64_t pos = offset + bytes_written;
        const uint64_t remaining = size - bytes_written;
        const uint32_t offset_in_cluster = (uint32_t)(pos % cluster_size);
        const uint32_t sector_in_cluster = offset_in_cluster / sector_size;
        const uint32_t sector_offset = offset_in_cluster % sector_size;

        if (sector_offset != 0 || remaining < sector_size) {
            // Partial sector: the only case that still needs a read-modify-write.
            if (!sector_buf) {
                sector_buf = static_cast<uint8_t *>(malloc(sector_size));
                if (!sector_buf)
                    break;
            }
            uint32_t chunk = sector_size - sector_offset;
            if (static_cast<uint64_t>(chunk) > remaining)
                chunk = (uint32_t)remaining;
            const uint64_t lba = cluster_to_lba(fs, cluster) + sector_in_cluster;
            if (fs->dev->read_blocks(fs->dev, lba, 1, sector_buf) < 0)
                break;
            kstring::memcpy(sector_buf + sector_offset, src + bytes_written, chunk);
            if (fs->dev->write_blocks(fs->dev, lba, 1, sector_buf) < 0)
                break;
            bytes_written += chunk;
        } else {
            // Sector-aligned whole sectors: skip the pre-read and coalesce a
            // physically contiguous run of clusters into a single transfer.
            const uint64_t run_lba = cluster_to_lba(fs, cluster) + sector_in_cluster;
            uint32_t run_sectors = 0;
            uint64_t run_bytes = 0;
            uint32_t run_cluster = cluster;
            uint32_t next_sector = sector_in_cluster;

            while (run_bytes + sector_size <= remaining) {
                const uint32_t avail = fs->sectors_per_cluster - next_sector;
                const uint64_t full_sectors_left = (remaining - run_bytes) / sector_size;
                uint32_t take = avail;
                if (static_cast<uint64_t>(take) > full_sectors_left)
                    take = (uint32_t)full_sectors_left;
                if (take == 0)
                    break;
                run_sectors += take;
                run_bytes += static_cast<uint64_t>(take) * sector_size;
                next_sector += take;
                if (next_sector < fs->sectors_per_cluster)
                    break; // run ends mid-cluster; leftover is a partial tail
                if (run_bytes + sector_size > remaining)
                    break; // data ends on (or inside) the cluster boundary
                uint32_t next = fat_next_cluster(fs, run_cluster);
                if (next >= FAT_CLUSTER_EOF) {
                    next = fat32_allocate_cluster(fs, run_cluster);
                    if (next >= FAT_CLUSTER_EOF)
                        break;
                }
                // Cluster numbers map linearly to LBAs, so only consecutive
                // cluster numbers form one contiguous DMA range.
                if (next != run_cluster + 1)
                    break;
                run_cluster = next;
                next_sector = 0;
            }

            if (run_sectors == 0)
                break;
            if (fs->dev->write_blocks(fs->dev, run_lba, run_sectors, src + bytes_written) < 0)
                break;
            bytes_written += run_bytes;
            cluster = run_cluster;
        }

        // Crossed a cluster boundary: continue from the next chain cluster.
        if (bytes_written < size && (offset + bytes_written) % cluster_size == 0) {
            uint32_t next = fat_next_cluster(fs, cluster);
            if (next >= FAT_CLUSTER_EOF) {
                next = fat32_allocate_cluster(fs, cluster);
                if (next >= FAT_CLUSTER_EOF)
                    break;
            }
            cluster = next;
        }

        if (bytes_written == prev_written)
            break; // safety: never spin without forward progress
    }

    free(sector_buf);

    // The page cache updates node->size before writeback, so an EOF write
    // must persist the directory size even when it is no longer "greater".
    if (bytes_written > 0 && offset + bytes_written >= node->size) {
        node->size = offset + bytes_written;
        uint32_t new_size = (uint32_t)node->size;
        if (!dir_update_short_entry(fs, node_data, set_entry_size, &new_size))
            KLOG(LogModule::Fs, LogLevel::Warn, "fat32: failed to persist new size for %s",
                 node_data->fs->volume_label);
    }
    if (bytes_written > 0) {
        // The modification time is stored when the file is closed or synced,
        // so a stream of writes costs one directory update.
        node->mtime = vfs_now();
        node_data->write_time_pending = true;
    }

    spinlock_release(&fs->lock);
    return (int64_t)bytes_written;
}

static int fat32_vfs_getdent(VNode *node, uint64_t index, VfsDirent *out);
static VNode *fat32_vfs_lookup(VNode *dir, const char *name);
static int fat32_vfs_create(VNode *dir, const char *name);
static int fat32_vfs_mkdir(VNode *dir, const char *name, mode_t mode);
static int fat32_vfs_unlink(VNode *dir, const char *name);
static int fat32_vfs_rename(VNode *old_dir, const char *old_name, VNode *new_dir, const char *new_name);
static int fat32_vfs_link(VNode *old_dir, const char *old_name, VNode *new_dir, const char *new_name);
static int fat32_vfs_symlink(VNode *dir, const char *name, const char *target);
static int fat32_vfs_readlink(VNode *node, char *out, size_t capacity);

} // namespace

void fat32_cache_invalidate(FAT32Filesystem *fs)
{
    if (fs)
        fs->fat_cache_valid = false;
}

VNodeOps fat32_file_ops = {.read = fat32_vfs_read,
                           .write = fat32_vfs_write,
                           .getdent = nullptr,
                           .poll = nullptr,
                           .ioctl = nullptr,
                           .lookup = nullptr,
                           .create = nullptr,
                           .mkdir = nullptr,
                           .unlink = nullptr,
                           .rename = nullptr,
                           .link = nullptr,
                           .symlink = nullptr,
                           .readlink = fat32_vfs_readlink,
                           .truncate = fat32_vfs_truncate,
                           .setattr = fat32_vfs_setattr,
                           .sync = fat32_vfs_sync,
                           .close = fat32_vfs_close};

VNodeOps fat32_dir_ops = {.read = nullptr,
                          .write = nullptr,
                          .getdent = fat32_vfs_getdent,
                          .poll = nullptr,
                          .ioctl = nullptr,
                          .lookup = fat32_vfs_lookup,
                          .create = fat32_vfs_create,
                          .mkdir = fat32_vfs_mkdir,
                          .unlink = fat32_vfs_unlink,
                          .rename = fat32_vfs_rename,
                          .link = fat32_vfs_link,
                          .symlink = fat32_vfs_symlink,
                          .readlink = nullptr,
                          .truncate = nullptr,
                          .setattr = fat32_vfs_setattr,
                          .sync = fat32_vfs_sync,
                          .close = fat32_vfs_close};

namespace {

static VNode *make_vnode_from_record(FAT32Filesystem *fs, uint32_t dir_cluster, const DirRecord &record)
{
    const bool is_symlink = !record.is_dir && (record.attr & FAT_ATTR_SYMLINK) != 0;
    const bool is_hard_link = !record.is_dir && !is_symlink && (record.attr & FAT_ATTR_HARD_LINK) != 0;
    uint64_t nlink = 1;
    if (is_hard_link) {
        FAT32HardLinkWalk walk;
        const uint64_t flags = spinlock_acquire_irqsave(&fs->lock);
        const int walk_result = fat32_find_hard_links(fs, record.cluster, false, &walk);
        if (walk_result == 0) {
            nlink = walk.matches;
            fat32_hard_link_walk_free(&walk);
        }
        spinlock_release_irqrestore(&fs->lock, flags);
        // Zero cannot distinguish hard-linked empty files, and a lookup must
        // not invent a link count when part of the directory tree is unreadable.
        if (walk_result != 0 || nlink == 0)
            return nullptr;
    }

    auto *node_data = static_cast<FAT32Node *>(malloc(sizeof(FAT32Node)));
    if (!node_data)
        return nullptr;
    node_data->fs = fs;
    node_data->dir_cluster = dir_cluster;
    node_data->entry_start_index = record.entry_start_index;
    node_data->entry_count = record.entry_count;
    node_data->read_cluster_index = UINT64_MAX;
    node_data->read_cluster = 0;
    node_data->write_time_pending = false;
    VNode *node = vfs_create_vnode(record.cluster, record.size, record.is_dir,
                                   record.is_dir ? &fat32_dir_ops : &fat32_file_ops, node_data);
    // FAT has no mode bits: everything is executable, and the read-only
    // attribute clears the write bits. Link type bits come from the reserved
    // attributes rather than from the contents of the target file.
    if (node) {
        const uint32_t type = record.is_dir ? S_IFDIR : (is_symlink ? S_IFLNK : S_IFREG);
        node->mode = type | ((record.attr & FAT_ATTR_READ_ONLY) != 0 ? 0555 : 0755);
        node->nlink = nlink;
        node->mtime = fat_decode_datetime(record.write_date, record.write_time);
        node->atime = fat_decode_date(record.access_date);
        node->ctime = fat_decode_datetime(record.create_date, record.create_time);
        // FAT leaves the access date empty more often than not.
        if (node->atime == 0)
            node->atime = node->mtime;
    } else {
        free(node_data);
    }
    return node;
}

static VNode *fat32_vfs_lookup(VNode *dir, const char *name)
{
    if (!dir || !dir->is_dir)
        return nullptr;
    auto *dir_data = static_cast<FAT32Node *>(dir->fs_data);
    if (!dir_data || !dir_data->fs)
        return nullptr;

    const uint64_t fs_flags = spinlock_acquire_irqsave(&dir_data->fs->lock);
    DirChain chain;
    if (!dir_chain_load(dir_data->fs, (uint32_t)dir->inode_id, &chain)) {
        spinlock_release_irqrestore(&dir_data->fs->lock, fs_flags);
        return nullptr;
    }
    DirRecord record = {};
    bool found = dir_find_record(&chain, name, &record);
    dir_chain_free(&chain);
    spinlock_release_irqrestore(&dir_data->fs->lock, fs_flags);
    return found ? make_vnode_from_record(dir_data->fs, (uint32_t)dir->inode_id, record) : nullptr;
}

static int fat32_vfs_getdent(VNode *node, uint64_t index, VfsDirent *out)
{
    if (!node || !node->is_dir || !out)
        return -EINVAL;
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (!node_data || !node_data->fs)
        return -EIO;

    const uint64_t fs_flags = spinlock_acquire_irqsave(&node_data->fs->lock);
    DirChain chain;
    if (!dir_chain_load(node_data->fs, (uint32_t)node->inode_id, &chain)) {
        spinlock_release_irqrestore(&node_data->fs->lock, fs_flags);
        return -EIO;
    }

    uint32_t cursor = 0;
    uint64_t current = 0;
    DirRecord record = {};
    int result = -ENOENT;
    while (dir_scan_record(&chain, &cursor, &record)) {
        if (current++ == index) {
            out->ino = record.cluster;
            out->type = record.is_dir ? DT_DIR : ((record.attr & FAT_ATTR_SYMLINK) != 0 ? DT_LNK : DT_REG);
            kstring::strncpy(out->name, record.name, sizeof(out->name) - 1);
            out->name[sizeof(out->name) - 1] = '\0';
            result = 0;
            break;
        }
    }

    dir_chain_free(&chain);
    spinlock_release_irqrestore(&node_data->fs->lock, fs_flags);
    return result;
}

static int fat32_vfs_create(VNode *dir, const char *name)
{
    if (!dir || !name || name[0] == '\0')
        return -1;
    auto *dir_data = static_cast<FAT32Node *>(dir->fs_data);
    if (!dir_data || !dir_data->fs)
        return -1;

    const uint64_t fs_flags = spinlock_acquire_irqsave(&dir_data->fs->lock);
    DirChain chain;
    if (!dir_chain_load(dir_data->fs, (uint32_t)dir->inode_id, &chain)) {
        spinlock_release_irqrestore(&dir_data->fs->lock, fs_flags);
        return -1;
    }
    if (dir_find_record(&chain, name, nullptr)) {
        dir_chain_free(&chain);
        spinlock_release_irqrestore(&dir_data->fs->lock, fs_flags);
        return -1;
    }

    FAT32DirEntry entries[21];
    int entry_count = build_dir_entries(&chain, name, FAT_ATTR_ARCHIVE, 0, 0, entries, 21);
    if (entry_count <= 0) {
        dir_chain_free(&chain);
        spinlock_release_irqrestore(&dir_data->fs->lock, fs_flags);
        return -1;
    }

    uint32_t start_index = 0;
    if (!dir_find_free_range(&chain, (uint32_t)entry_count, &start_index)) {
        dir_chain_free(&chain);
        spinlock_release_irqrestore(&dir_data->fs->lock, fs_flags);
        return -1;
    }
    for (int i = 0; i < entry_count; i++) {
        FAT32DirEntry *slot = dir_chain_entry(&chain, start_index + (uint32_t)i);
        if (!slot) {
            dir_chain_free(&chain);
            spinlock_release_irqrestore(&dir_data->fs->lock, fs_flags);
            return -1;
        }
        *slot = entries[i];
    }

    bool ok = dir_chain_save(&chain);
    dir_chain_free(&chain);
    spinlock_release_irqrestore(&dir_data->fs->lock, fs_flags);
    return ok ? 0 : -1;
}

static int fat32_vfs_mkdir(VNode *dir, const char *name, mode_t mode)
{
    if (!dir || !name || name[0] == '\0')
        return -1;
    const uint32_t permissions = mode & 07777u;
    if (permissions != 0555u && permissions != 0755u)
        return -EPERM;
    auto *dir_data = static_cast<FAT32Node *>(dir->fs_data);
    if (!dir_data)
        return -1;
    FAT32Filesystem *fs = dir_data->fs;
    if (!fs)
        return -1;

    spinlock_acquire(&fs->lock);
    DirChain chain;
    if (!dir_chain_load(fs, (uint32_t)dir->inode_id, &chain)) {
        spinlock_release(&fs->lock);
        return -1;
    }
    if (dir_find_record(&chain, name, nullptr)) {
        dir_chain_free(&chain);
        spinlock_release(&fs->lock);
        return -1;
    }

    uint32_t new_cluster = fat32_allocate_cluster(fs, 0);
    if (new_cluster >= FAT_CLUSTER_EOF) {
        dir_chain_free(&chain);
        spinlock_release(&fs->lock);
        return -1;
    }

    FAT32DirEntry entries[21];
    const uint8_t attributes = FAT_ATTR_DIRECTORY | (permissions == 0555u ? FAT_ATTR_READ_ONLY : 0);
    int entry_count = build_dir_entries(&chain, name, attributes, new_cluster, 0, entries, 21);
    if (entry_count <= 0) {
        dir_chain_free(&chain);
        spinlock_release(&fs->lock);
        return -1;
    }

    uint32_t start_index = 0;
    if (!dir_find_free_range(&chain, (uint32_t)entry_count, &start_index)) {
        dir_chain_free(&chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    for (int i = 0; i < entry_count; i++) {
        FAT32DirEntry *slot = dir_chain_entry(&chain, start_index + (uint32_t)i);
        if (!slot) {
            dir_chain_free(&chain);
            spinlock_release(&fs->lock);
            return -1;
        }
        *slot = entries[i];
    }
    if (!dir_chain_save(&chain)) {
        dir_chain_free(&chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    dir_chain_free(&chain);

    DirChain new_dir_chain;
    if (!dir_chain_load(fs, new_cluster, &new_dir_chain)) {
        spinlock_release(&fs->lock);
        return -1;
    }
    FAT32DirEntry *dot = dir_chain_entry(&new_dir_chain, 0);
    FAT32DirEntry *dotdot = dir_chain_entry(&new_dir_chain, 1);
    if (!dot || !dotdot) {
        dir_chain_free(&new_dir_chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    kstring::zero_memory(dot, sizeof(FAT32DirEntry));
    kstring::zero_memory(dotdot, sizeof(FAT32DirEntry));
    kstring::memcpy(dot->name, ".          ", 11);
    dot->attr = FAT_ATTR_DIRECTORY;
    dot->cluster_low = (uint16_t)(new_cluster & 0xFFFF);
    dot->cluster_high = (uint16_t)((new_cluster >> 16) & 0xFFFF);
    kstring::memcpy(dotdot->name, "..         ", 11);
    dotdot->attr = FAT_ATTR_DIRECTORY;
    uint32_t parent_cluster = (uint32_t)dir->inode_id;
    if (parent_cluster == fs->root_dir_cluster)
        parent_cluster = 0;
    dotdot->cluster_low = (uint16_t)(parent_cluster & 0xFFFF);
    dotdot->cluster_high = (uint16_t)((parent_cluster >> 16) & 0xFFFF);
    bool ok = dir_chain_save(&new_dir_chain);
    dir_chain_free(&new_dir_chain);
    spinlock_release(&fs->lock);
    return ok ? 0 : -1;
}

static bool fat32_dir_is_empty(FAT32Filesystem *fs, uint32_t cluster)
{
    DirChain chain;
    if (!dir_chain_load(fs, cluster, &chain))
        return false;
    uint32_t cursor = 0;
    DirRecord record = {};
    while (dir_scan_record(&chain, &cursor, &record)) {
        if (kstring::strcmp(record.name, ".") == 0 || kstring::strcmp(record.name, "..") == 0)
            continue;
        dir_chain_free(&chain);
        return false;
    }
    dir_chain_free(&chain);
    return true;
}

static int fat32_vfs_unlink(VNode *dir, const char *name)
{
    if (!dir || !name || name[0] == '\0')
        return -1;
    auto *dir_data = static_cast<FAT32Node *>(dir->fs_data);
    if (!dir_data)
        return -1;
    FAT32Filesystem *fs = dir_data->fs;
    if (!fs)
        return -1;

    spinlock_acquire(&fs->lock);
    DirChain chain;
    if (!dir_chain_load(fs, (uint32_t)dir->inode_id, &chain)) {
        spinlock_release(&fs->lock);
        return -1;
    }
    DirRecord record = {};
    if (!dir_find_record(&chain, name, &record)) {
        dir_chain_free(&chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    if (record.is_dir && !fat32_dir_is_empty(fs, record.cluster)) {
        dir_chain_free(&chain);
        spinlock_release(&fs->lock);
        return -1;
    }

    const bool is_hard_link =
        !record.is_dir && (record.attr & FAT_ATTR_SYMLINK) == 0 && (record.attr & FAT_ATTR_HARD_LINK) != 0;
    uint64_t link_count = 1;
    if (is_hard_link) {
        FAT32HardLinkWalk walk;
        const int walk_result = fat32_find_hard_links(fs, record.cluster, false, &walk);
        if (walk_result == 0) {
            link_count = walk.matches;
            fat32_hard_link_walk_free(&walk);
        }
        if (walk_result != 0 || link_count == 0) {
            dir_chain_free(&chain);
            spinlock_release(&fs->lock);
            return -1;
        }
    }

    if (!dir_mark_deleted(&chain, record.entry_start_index, record.entry_count)) {
        dir_chain_free(&chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    bool ok = dir_chain_save(&chain);
    dir_chain_free(&chain);
    if (!ok) {
        spinlock_release(&fs->lock);
        return -1;
    }

    // Removing one of several names only removes that directory entry. The
    // last marked alias owns the shared chain and releases it.
    if ((!is_hard_link || link_count == 1) && record.cluster >= 2)
        fat32_free_chain(fs, record.cluster);
    spinlock_release(&fs->lock);
    return 0;
}

static bool update_directory_parent(FAT32Filesystem *fs, uint32_t dir_cluster, uint32_t new_parent_cluster)
{
    DirChain chain;
    if (!dir_chain_load(fs, dir_cluster, &chain))
        return false;
    FAT32DirEntry *dotdot = dir_chain_entry(&chain, 1);
    if (!dotdot) {
        dir_chain_free(&chain);
        return false;
    }
    if (new_parent_cluster == fs->root_dir_cluster)
        new_parent_cluster = 0;
    dotdot->cluster_low = (uint16_t)(new_parent_cluster & 0xFFFF);
    dotdot->cluster_high = (uint16_t)((new_parent_cluster >> 16) & 0xFFFF);
    bool ok = dir_chain_save(&chain);
    dir_chain_free(&chain);
    return ok;
}

static int fat32_vfs_rename(VNode *old_dir, const char *old_name, VNode *new_dir, const char *new_name)
{
    if (!old_dir || !new_dir || !old_name || !new_name)
        return -1;
    auto *old_data = static_cast<FAT32Node *>(old_dir->fs_data);
    auto *new_data = static_cast<FAT32Node *>(new_dir->fs_data);
    if (!old_data || !new_data || old_data->fs != new_data->fs)
        return -1;
    FAT32Filesystem *fs = old_data->fs;
    if (!fs)
        return -1;

    spinlock_acquire(&fs->lock);
    DirChain old_chain;
    if (!dir_chain_load(fs, (uint32_t)old_dir->inode_id, &old_chain)) {
        spinlock_release(&fs->lock);
        return -1;
    }
    DirRecord record = {};
    if (!dir_find_record(&old_chain, old_name, &record)) {
        dir_chain_free(&old_chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    if ((uint32_t)old_dir->inode_id == (uint32_t)new_dir->inode_id) {
        bool case_only_rename = name_equal_ci(old_name, new_name) && kstring::strcmp(old_name, new_name) != 0;
        if (!case_only_rename && name_equal_ci(old_name, new_name)) {
            dir_chain_free(&old_chain);
            spinlock_release(&fs->lock);
            return 0;
        }
        if (!case_only_rename && dir_find_record(&old_chain, new_name, nullptr)) {
            dir_chain_free(&old_chain);
            spinlock_release(&fs->lock);
            return -1;
        }
        if (!dir_mark_deleted(&old_chain, record.entry_start_index, record.entry_count)) {
            dir_chain_free(&old_chain);
            spinlock_release(&fs->lock);
            return -1;
        }
        FAT32DirEntry entries[21];
        int entry_count =
            build_dir_entries(&old_chain, new_name, record.attr, record.cluster, record.size, entries, 21);
        if (entry_count > 0 && !record.is_dir && (record.attr & FAT_ATTR_SYMLINK) == 0 &&
            (record.attr & FAT_ATTR_HARD_LINK) != 0) {
            dir_copy_record_times(&entries[entry_count - 1], record);
        }
        if (entry_count <= 0) {
            dir_chain_free(&old_chain);
            spinlock_release(&fs->lock);
            return -1;
        }
        uint32_t start = 0;
        if (!dir_find_free_range(&old_chain, (uint32_t)entry_count, &start)) {
            dir_chain_free(&old_chain);
            spinlock_release(&fs->lock);
            return -1;
        }
        for (int i = 0; i < entry_count; i++) {
            FAT32DirEntry *slot = dir_chain_entry(&old_chain, start + (uint32_t)i);
            if (!slot) {
                dir_chain_free(&old_chain);
                spinlock_release(&fs->lock);
                return -1;
            }
            *slot = entries[i];
        }
        bool ok = dir_chain_save(&old_chain);
        dir_chain_free(&old_chain);
        spinlock_release(&fs->lock);
        return ok ? 0 : -1;
    }

    DirChain new_chain;
    if (!dir_chain_load(fs, (uint32_t)new_dir->inode_id, &new_chain)) {
        dir_chain_free(&old_chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    if (dir_find_record(&new_chain, new_name, nullptr)) {
        dir_chain_free(&old_chain);
        dir_chain_free(&new_chain);
        spinlock_release(&fs->lock);
        return -1;
    }

    FAT32DirEntry entries[21];
    int entry_count = build_dir_entries(&new_chain, new_name, record.attr, record.cluster, record.size, entries, 21);
    if (entry_count > 0 && !record.is_dir && (record.attr & FAT_ATTR_SYMLINK) == 0 &&
        (record.attr & FAT_ATTR_HARD_LINK) != 0) {
        dir_copy_record_times(&entries[entry_count - 1], record);
    }
    if (entry_count <= 0) {
        dir_chain_free(&old_chain);
        dir_chain_free(&new_chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    uint32_t new_start = 0;
    if (!dir_find_free_range(&new_chain, (uint32_t)entry_count, &new_start)) {
        dir_chain_free(&old_chain);
        dir_chain_free(&new_chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    for (int i = 0; i < entry_count; i++) {
        FAT32DirEntry *slot = dir_chain_entry(&new_chain, new_start + (uint32_t)i);
        if (!slot) {
            dir_chain_free(&old_chain);
            dir_chain_free(&new_chain);
            spinlock_release(&fs->lock);
            return -1;
        }
        *slot = entries[i];
    }
    if (!dir_chain_save(&new_chain)) {
        dir_chain_free(&old_chain);
        dir_chain_free(&new_chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    dir_chain_free(&new_chain);

    if (!dir_mark_deleted(&old_chain, record.entry_start_index, record.entry_count)) {
        dir_chain_free(&old_chain);
        spinlock_release(&fs->lock);
        return -1;
    }
    bool old_ok = dir_chain_save(&old_chain);
    dir_chain_free(&old_chain);
    if (!old_ok) {
        spinlock_release(&fs->lock);
        return -1;
    }

    if (record.is_dir)
        update_directory_parent(fs, record.cluster, (uint32_t)new_dir->inode_id);
    spinlock_release(&fs->lock);
    return 0;
}

static int fat32_vfs_link(VNode *old_dir, const char *old_name, VNode *new_dir, const char *new_name)
{
    if (!old_dir || !new_dir || !old_name || !new_name || old_name[0] == '\0' || new_name[0] == '\0')
        return -EINVAL;
    if (!old_dir->is_dir || !new_dir->is_dir)
        return -ENOTDIR;
    auto *old_data = static_cast<FAT32Node *>(old_dir->fs_data);
    auto *new_data = static_cast<FAT32Node *>(new_dir->fs_data);
    if (!old_data || !new_data || !old_data->fs || !new_data->fs)
        return -EIO;
    if (old_data->fs != new_data->fs)
        return -EXDEV;
    FAT32Filesystem *fs = old_data->fs;

    spinlock_acquire(&fs->lock);
    DirChain old_chain = {};
    DirChain new_chain = {};
    bool old_loaded = false;
    bool new_loaded = false;
    bool same_directory = false;
    bool source_changed = false;
    bool source_committed = false;
    bool destination_save_attempted = false;
    DirRecord record = {};
    FAT32DirEntry source_original = {};
    FAT32DirEntry entries[21];
    uint32_t allocated_cluster = 0;
    uint32_t source_index = 0;
    int result = 0;

    do {
        if (!dir_chain_load(fs, static_cast<uint32_t>(old_dir->inode_id), &old_chain)) {
            result = -EIO;
            break;
        }
        old_loaded = true;
        if (!dir_find_record(&old_chain, old_name, &record)) {
            result = -ENOENT;
            break;
        }
        if (record.is_dir || (record.attr & FAT_ATTR_DIRECTORY) != 0) {
            result = -EPERM;
            break;
        }
        if ((record.attr & FAT_ATTR_SYMLINK) != 0) {
            result = -EPERM;
            break;
        }
        if (record.cluster != 0 && !fat_cluster_valid(fs, record.cluster)) {
            result = -EIO;
            break;
        }

        same_directory = old_dir->inode_id == new_dir->inode_id;
        DirChain *destination = &old_chain;
        if (!same_directory) {
            if (!dir_chain_load(fs, static_cast<uint32_t>(new_dir->inode_id), &new_chain)) {
                result = -EIO;
                break;
            }
            new_loaded = true;
            destination = &new_chain;
        }
        if (dir_find_record(destination, new_name, nullptr)) {
            result = -EEXIST;
            break;
        }

        source_index = record.entry_start_index + record.entry_count - 1;
        FAT32DirEntry *source = dir_chain_entry(&old_chain, source_index);
        if (!source) {
            result = -EIO;
            break;
        }
        source_original = *source;
        if ((record.attr & FAT_ATTR_HARD_LINK) == 0) {
            source_changed = true;
            if (record.cluster == 0) {
                result = fat32_allocate_cluster_checked(fs, 0, &allocated_cluster);
                if (result != 0)
                    break;
                record.cluster = allocated_cluster;
            }
            source = dir_chain_entry(&old_chain, source_index);
            if (!source) {
                result = -EIO;
                break;
            }
            source->attr |= FAT_ATTR_HARD_LINK;
            source->cluster_low = static_cast<uint16_t>(record.cluster & 0xFFFF);
            source->cluster_high = static_cast<uint16_t>((record.cluster >> 16) & 0xFFFF);
            if (!dir_chain_save(&old_chain)) {
                source = dir_chain_entry(&old_chain, source_index);
                if (source) {
                    *source = source_original;
                    if (dir_chain_save(&old_chain) && allocated_cluster != 0) {
                        fat32_free_chain(fs, allocated_cluster);
                        allocated_cluster = 0;
                    }
                }
                result = -EIO;
                break;
            }
            source_committed = true;
            record.attr |= FAT_ATTR_HARD_LINK;
        } else if (record.cluster == 0) {
            // Alias scans deliberately reject inode zero; never propagate a
            // malformed pre-existing hard link to another directory.
            result = -EIO;
            break;
        }

        const int entry_count =
            build_dir_entries(destination, new_name, record.attr, record.cluster, record.size, entries, 21);
        if (entry_count <= 0) {
            result = -EINVAL;
            break;
        }
        // All names of one file carry the same creation, access and
        // modification timestamps, not the time at which this alias was made.
        dir_copy_record_times(&entries[entry_count - 1], record);

        uint32_t start = 0;
        if (!dir_find_free_range(destination, static_cast<uint32_t>(entry_count), &start)) {
            result = -ENOSPC;
            break;
        }
        bool slots_ok = true;
        for (int i = 0; i < entry_count; i++) {
            FAT32DirEntry *slot = dir_chain_entry(destination, start + static_cast<uint32_t>(i));
            if (!slot) {
                slots_ok = false;
                break;
            }
            *slot = entries[i];
        }
        if (!slots_ok) {
            result = -EIO;
            break;
        }

        destination_save_attempted = true;
        if (!dir_chain_save(destination)) {
            // The device may have accepted part of the new alias. Keep the
            // source marked (and its newly allocated cluster, if any), so even
            // that uncertain outcome cannot leave an unmarked shared owner.
            result = -EIO;
            break;
        }
    } while (false);

    if (result != 0 && source_changed && source_committed && !destination_save_attempted) {
        // No destination write was attempted, so restoring the source cannot
        // strand a visible alias. Only release an allocated empty-file cluster
        // after that restoration itself reaches the device.
        FAT32DirEntry *source = dir_chain_entry(&old_chain, source_index);
        if (source) {
            *source = source_original;
            if (dir_chain_save(&old_chain) && allocated_cluster != 0) {
                fat32_free_chain(fs, allocated_cluster);
                allocated_cluster = 0;
            }
        }
    }

    if (old_loaded)
        dir_chain_free(&old_chain);
    if (new_loaded)
        dir_chain_free(&new_chain);
    spinlock_release(&fs->lock);
    return result;
}

// Write a new, unreachable chain containing exactly the target bytes. The
// caller publishes its directory entry only after this succeeds.
static int fat32_store_symlink_target(FAT32Filesystem *fs, const char *target, size_t target_len, uint32_t *out_first)
{
    *out_first = 0;
    const uint32_t cluster_size = fs->bytes_per_sector * fs->sectors_per_cluster;
    const uint32_t needed = static_cast<uint32_t>(target_len / cluster_size + (target_len % cluster_size != 0));
    auto *buffer = static_cast<uint8_t *>(malloc(cluster_size));
    if (!buffer)
        return -ENOMEM;

    uint32_t first = 0;
    uint32_t last = 0;
    int result = 0;
    for (uint32_t i = 0; i < needed; i++) {
        uint32_t cluster = 0;
        result = fat32_allocate_cluster_checked(fs, last, &cluster);
        if (result != 0)
            break;
        if (first == 0)
            first = cluster;
        last = cluster;
    }

    size_t offset = 0;
    uint32_t cluster = first;
    while (result == 0 && offset < target_len) {
        size_t chunk = target_len - offset;
        if (chunk > cluster_size)
            chunk = cluster_size;
        kstring::zero_memory(buffer, cluster_size);
        kstring::memcpy(buffer, target + offset, chunk);
        if (fs->dev->write_blocks(fs->dev, cluster_to_lba(fs, cluster), fs->sectors_per_cluster, buffer) !=
            fs->sectors_per_cluster) {
            result = -EIO;
            break;
        }
        offset += chunk;
        if (offset < target_len) {
            uint32_t next = 0;
            result = fat32_read_entry(fs, cluster, &next);
            if (result != 0 || !fat_cluster_valid(fs, next)) {
                result = result != 0 ? result : -EIO;
                break;
            }
            cluster = next;
        }
    }
    free(buffer);

    if (result != 0) {
        if (first != 0)
            fat32_free_chain(fs, first);
        return result;
    }
    *out_first = first;
    return 0;
}

static int fat32_vfs_symlink(VNode *dir, const char *name, const char *target)
{
    if (!dir || !name || !target || name[0] == '\0')
        return -EINVAL;
    if (!dir->is_dir)
        return -ENOTDIR;
    if (target[0] == '\0')
        return -ENOENT;
    auto *dir_data = static_cast<FAT32Node *>(dir->fs_data);
    if (!dir_data || !dir_data->fs)
        return -EIO;
    FAT32Filesystem *fs = dir_data->fs;
    const size_t target_len = kstring::strlen(target);
    if (target_len > UINT32_MAX)
        return -EFBIG;

    spinlock_acquire(&fs->lock);
    DirChain chain = {};
    bool loaded = false;
    FAT32DirEntry entries[21];
    FAT32DirEntry previous[21];
    uint32_t first_cluster = 0;
    int result = 0;

    do {
        if (!dir_chain_load(fs, static_cast<uint32_t>(dir->inode_id), &chain)) {
            result = -EIO;
            break;
        }
        loaded = true;
        if (dir_find_record(&chain, name, nullptr)) {
            result = -EEXIST;
            break;
        }

        const int entry_count = build_dir_entries(&chain, name, FAT_ATTR_ARCHIVE | FAT_ATTR_SYMLINK, 0,
                                                  static_cast<uint32_t>(target_len), entries, 21);
        if (entry_count <= 0) {
            result = -EINVAL;
            break;
        }
        uint32_t start = 0;
        if (!dir_find_free_range(&chain, static_cast<uint32_t>(entry_count), &start)) {
            result = -ENOSPC;
            break;
        }
        for (int i = 0; i < entry_count; i++) {
            const FAT32DirEntry *slot = dir_chain_entry(&chain, start + static_cast<uint32_t>(i));
            if (!slot) {
                result = -EIO;
                break;
            }
            previous[i] = *slot;
        }
        if (result != 0)
            break;

        result = fat32_store_symlink_target(fs, target, target_len, &first_cluster);
        if (result != 0)
            break;
        entries[entry_count - 1].cluster_low = static_cast<uint16_t>(first_cluster & 0xFFFF);
        entries[entry_count - 1].cluster_high = static_cast<uint16_t>((first_cluster >> 16) & 0xFFFF);
        for (int i = 0; i < entry_count; i++) {
            FAT32DirEntry *slot = dir_chain_entry(&chain, start + static_cast<uint32_t>(i));
            if (!slot) {
                result = -EIO;
                break;
            }
            *slot = entries[i];
        }
        if (result != 0) {
            fat32_free_chain(fs, first_cluster);
            first_cluster = 0;
            break;
        }

        if (!dir_chain_save(&chain)) {
            // Restore the old free/deleted slots before releasing the target
            // chain. If the rollback itself fails, retain the chain because a
            // partially written symlink may already refer to it.
            for (int i = 0; i < entry_count; i++) {
                FAT32DirEntry *slot = dir_chain_entry(&chain, start + static_cast<uint32_t>(i));
                if (slot)
                    *slot = previous[i];
            }
            if (dir_chain_save(&chain)) {
                fat32_free_chain(fs, first_cluster);
                first_cluster = 0;
            }
            result = -EIO;
            break;
        }
    } while (false);

    if (loaded)
        dir_chain_free(&chain);
    spinlock_release(&fs->lock);
    return result;
}

static int fat32_vfs_readlink(VNode *node, char *out, size_t capacity)
{
    if (!node || !out || capacity == 0)
        return -EINVAL;
    out[0] = '\0';
    if ((node->mode & S_IFMT) != S_IFLNK)
        return -EINVAL;
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (!node_data || !node_data->fs || node->size > UINT32_MAX)
        return -EIO;
    const size_t length = static_cast<size_t>(node->size);
    if (length >= capacity)
        return -ENAMETOOLONG;
    if (length == 0)
        return 0;
    if (node->inode_id == 0)
        return -EIO;

    const int64_t read = fat32_vfs_read(node, out, length, 0, nullptr);
    if (read != static_cast<int64_t>(length)) {
        out[0] = '\0';
        return -EIO;
    }
    out[length] = '\0';
    return 0;
}

} // namespace

bool fat32_name_requires_lfn(const char *name)
{
    return name_requires_lfn(name);
}

void fat32_format_short_name(const char *name, uint32_t suffix, uint8_t out[11])
{
    format_short_name(name, suffix, out);
}

bool fat32_parse_boot_sector(const uint8_t *boot_sector, FAT32Filesystem *fs_out)
{
    if (!boot_sector || !fs_out)
        return false;

    auto *bs = reinterpret_cast<const FAT32BootSector *>(boot_sector);
    // FAT32 requires a power-of-two cluster size of at most 128 sectors and
    // at least one reserved sector (the boot sector itself).
    const uint32_t spc = bs->sectors_per_cluster;
    if ((bs->bytes_per_sector != 512 && bs->bytes_per_sector != 4096) || spc == 0 || spc > 128 ||
        (spc & (spc - 1)) != 0 || bs->sectors_per_fat_32 == 0 || bs->root_cluster < 2 || bs->fat_count == 0 ||
        bs->reserved_sectors == 0) {
        return false;
    }

    *fs_out = {};
    fs_out->bytes_per_sector = bs->bytes_per_sector;
    fs_out->sectors_per_cluster = bs->sectors_per_cluster;
    fs_out->reserved_sectors = bs->reserved_sectors;
    fs_out->fat_count = bs->fat_count;
    fs_out->sectors_per_fat = bs->sectors_per_fat_32;
    fs_out->root_dir_cluster = bs->root_cluster;
    fs_out->fsinfo_sector = bs->fsinfo_sector;
    fs_out->total_sectors = (bs->total_sectors_16 != 0) ? bs->total_sectors_16 : bs->total_sectors_32;
    // Compute in 64-bit: crafted fat_count/sectors_per_fat could wrap u32.
    const uint64_t data_start64 = fs_out->reserved_sectors + (uint64_t)fs_out->fat_count * fs_out->sectors_per_fat;
    if (data_start64 > UINT32_MAX || fs_out->total_sectors <= (uint32_t)data_start64)
        return false;
    const uint32_t data_start = (uint32_t)data_start64;
    fs_out->cluster_count = (fs_out->total_sectors - data_start) / fs_out->sectors_per_cluster;
    // Cluster numbers run from 2; anything past the last cluster is invalid.
    if (fs_out->root_dir_cluster >= fs_out->cluster_count + 2)
        return false;
    fs_out->next_free_cluster = 2;
    fs_out->free_cluster_count = FAT32_FSINFO_UNKNOWN;
    kstring::memcpy(fs_out->volume_label, bs->volume_label, 11);
    fs_out->volume_label[11] = '\0';
    trim_label(fs_out->volume_label);
    return true;
}

bool fat32_init(BlockDevice *dev, FAT32Filesystem *fs_out)
{
    if (!dev || !fs_out)
        return false;

    uint32_t boot_buffer_size = dev->block_size > 512 ? static_cast<uint32_t>(dev->block_size) : 512u;
    uint8_t *boot_sector = static_cast<uint8_t *>(malloc(boot_buffer_size));
    if (!boot_sector)
        return false;

    if (dev->read_blocks(dev, 0, 1, boot_sector) < 0) {
        KLOG(LogModule::Fs, LogLevel::Error, "fat32: failed to read boot sector from %s",
             dev->name ? dev->name : "(unnamed)");
        free(boot_sector);
        return false;
    }

    FAT32Filesystem parsed = {};
    if (!fat32_parse_boot_sector(boot_sector, &parsed)) {
        free(boot_sector);
        return false;
    }
    free(boot_sector);

    if (dev->block_size != parsed.bytes_per_sector) {
        KLOG(LogModule::Fs, LogLevel::Warn, "fat32: %s block size %llu does not match FAT sector size %u",
             dev->name ? dev->name : "(unnamed)", dev->block_size, parsed.bytes_per_sector);
        return false;
    }

    *fs_out = parsed;
    fs_out->dev = dev;
    fat32_load_fsinfo(fs_out);

    KLOG(LogModule::Fs, LogLevel::Info, "fat32: initialized on %s label=%s", dev->name ? dev->name : "(unnamed)",
         fs_out->volume_label[0] ? fs_out->volume_label : "(none)");
    return true;
}

VNode *fat32_get_root(FAT32Filesystem *fs)
{
    if (!fs)
        return nullptr;
    auto *node_data = static_cast<FAT32Node *>(malloc(sizeof(FAT32Node)));
    if (!node_data)
        return nullptr;
    node_data->fs = fs;
    node_data->dir_cluster = fs->root_dir_cluster;
    node_data->entry_start_index = 0;
    node_data->entry_count = 0;
    node_data->read_cluster_index = UINT64_MAX;
    node_data->read_cluster = 0;
    node_data->write_time_pending = false;
    VNode *root = vfs_create_vnode(fs->root_dir_cluster, 0, true, &fat32_dir_ops, node_data);
    if (!root)
        free(node_data);
    return root;
}

int fat32_statfs(VNode *root, struct statfs *out)
{
    if (!root || !out || !root->fs_data)
        return -EINVAL;
    const auto *data = static_cast<const FAT32Node *>(root->fs_data);
    FAT32Filesystem *fs = data->fs;
    if (!fs)
        return -ENODEV;

    const uint64_t flags = spinlock_acquire_irqsave(&fs->lock);
    out->f_bsize = out->f_frsize = fs->bytes_per_sector * fs->sectors_per_cluster;
    out->f_blocks = fs->cluster_count;
    out->f_bfree = out->f_bavail = fs->free_cluster_count;
    spinlock_release_irqrestore(&fs->lock, flags);
    return 0;
}

bool fat32_vnodes_same_file(const VNode *a, const VNode *b)
{
    if (a == b)
        return true;
    if (!a || !b || a->ops != &fat32_file_ops || b->ops != &fat32_file_ops)
        return false;
    const auto *a_data = static_cast<const FAT32Node *>(a->fs_data);
    const auto *b_data = static_cast<const FAT32Node *>(b->fs_data);
    if (!a_data || !b_data || a_data->fs != b_data->fs)
        return false;

    if (a_data->dir_cluster == b_data->dir_cluster && a_data->entry_start_index == b_data->entry_start_index &&
        a_data->entry_count == b_data->entry_count) {
        return true;
    }
    // Rename can change the directory coordinates of a newer lookup. A shared
    // nonzero first cluster identifies the same storage across that change and
    // across every hard-linked name. Empty hard links retain a cluster too.
    return a->inode_id != 0 && a->inode_id == b->inode_id;
}

BlockDevice *fat32_vnode_device(VNode *node)
{
    if (!node || node->ops != &fat32_file_ops)
        return nullptr;
    auto *node_data = static_cast<FAT32Node *>(node->fs_data);
    if (!node_data || !node_data->fs)
        return nullptr;
    return node_data->fs->dev;
}
