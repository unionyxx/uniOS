#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statfs.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-kP] [file ...]";

static uint64_t scale_blocks(uint64_t count, uint64_t block_size, bool round_up)
{
    if (count != 0 && block_size > UINT64_MAX / count)
        return UINT64_MAX;
    const uint64_t bytes = count * block_size;
    return bytes / 1024 + (round_up && bytes % 1024 != 0 ? 1u : 0u);
}

static void print_row(CuBuf *out, const char *source, const char *mount, const struct statfs *stats)
{
    const uint64_t block_size = stats->f_frsize != 0 ? stats->f_frsize : (uint64_t)stats->f_bsize;
    const uint64_t available_blocks = stats->f_bavail < stats->f_blocks ? stats->f_bavail : stats->f_blocks;
    const uint64_t used_blocks = stats->f_blocks - available_blocks;
    const uint64_t total = scale_blocks(stats->f_blocks, block_size, true);
    const uint64_t used = scale_blocks(used_blocks, block_size, true);
    const uint64_t available = scale_blocks(available_blocks, block_size, false);
    const uint64_t capacity = stats->f_blocks == 0 ? 0 : (used_blocks * 100 + stats->f_blocks - 1) / stats->f_blocks;

    char line[512];
    const int length =
        snprintf(line, sizeof(line), "%-16s %12llu %12llu %12llu %4llu%% %s\n", source, (unsigned long long)total,
                 (unsigned long long)used, (unsigned long long)available, (unsigned long long)capacity, mount);
    if (length > 0)
        cu_buf_put(out, line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line));
}

static bool print_path(CuBuf *out, const char *path, const char *source, const char *mount)
{
    struct statfs stats;
    if (statfs(path, &stats) != 0) {
        cu_fail(path);
        return false;
    }
    print_row(out, source, mount, &stats);
    return true;
}

static void source_for(const char *path, const struct VolumeInfo *volumes, int count, const char **source,
                       const char **mount)
{
    size_t best = 0;
    *source = *mount = path;
    for (int i = 0; i < count; i++) {
        const size_t length = strlen(volumes[i].mount_path);
        if (length < best || strncmp(path, volumes[i].mount_path, length) != 0)
            continue;
        if (path[length] != '\0' && path[length] != '/' && !(length == 1 && volumes[i].mount_path[0] == '/'))
            continue;
        best = length;
        *source = volumes[i].source_device;
        *mount = volumes[i].mount_path;
    }
}

COREUTIL_COMMAND(df)
{
    while (cu_getopt(argc, argv, "kP", synopsis) != -1) {
        // The one output format already uses 1024-byte blocks.
    }

    CuBuf out = {NULL, 0, 0};
    cu_buf_puts(&out, "Filesystem        1024-blocks         Used    Available Capacity Mounted on\n");
    int status = 0;
    struct VolumeInfo volumes[16];
    const int count = get_volumes(volumes, 16);
    if (count < 0) {
        cu_fail("volumes");
        free(out.data);
        return 1;
    }

    if (optind == argc) {
        for (int i = 0; i < count; i++) {
            if (!print_path(&out, volumes[i].mount_path, volumes[i].source_device, volumes[i].mount_path))
                status = 1;
        }
    } else {
        for (int i = optind; i < argc; i++) {
            const char *source;
            const char *mount;
            source_for(argv[i], volumes, count, &source, &mount);
            if (!print_path(&out, argv[i], source, mount))
                status = 1;
        }
    }
    if (cu_write_all(STDOUT_FILENO, out.data, out.size) != CU_COPY_OK) {
        cu_fail("stdout");
        status = 1;
    }
    free(out.data);
    return status;
}
