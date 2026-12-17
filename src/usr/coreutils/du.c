#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "coreutils.h"

static const char synopsis[] = "[-a] [-s] [-k] [-c] [file ...]";

typedef struct
{
    bool all;
    bool summary;
    bool kilobytes;
    bool total;
    bool ok;
    CuBuf out;
} DuContext;

static void print_blocks(DuContext *context, uint64_t blocks, const char *path)
{
    const uint64_t displayed = context->kilobytes ? blocks / 2 + blocks % 2 : blocks;
    cu_buf_put_u64(&context->out, displayed);
    cu_buf_putc(&context->out, '\t');
    cu_buf_puts(&context->out, path);
    cu_buf_putc(&context->out, '\n');
}

static uint64_t disk_usage(const char *path, DuContext *context, unsigned int depth, bool operand)
{
    struct stat info;
    if (lstat(path, &info) != 0) {
        cu_fail(path);
        context->ok = false;
        return 0;
    }
    const uint64_t own = info.st_blocks > 0 ? (uint64_t)info.st_blocks : 0;
    if (!S_ISDIR(info.st_mode)) {
        if (operand || (context->all && !context->summary))
            print_blocks(context, own, path);
        return own;
    }
    if (depth > CU_TREE_MAX_DEPTH) {
        errno = ELOOP;
        cu_fail(path);
        context->ok = false;
        return own;
    }

    DIR *dir = opendir(path);
    if (!dir) {
        cu_fail(path);
        context->ok = false;
        return own;
    }
    uint64_t total = own;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0) {
                cu_fail(path);
                context->ok = false;
            }
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[CU_PATH_MAX];
        if (!cu_path_join(child, sizeof(child), path, entry->d_name)) {
            cu_fail(entry->d_name);
            context->ok = false;
            continue;
        }
        const uint64_t child_blocks = disk_usage(child, context, depth + 1, false);
        if (UINT64_MAX - total < child_blocks) {
            errno = EOVERFLOW;
            cu_fail(path);
            context->ok = false;
            total = UINT64_MAX;
        } else {
            total += child_blocks;
        }
    }
    if (closedir(dir) != 0) {
        cu_fail(path);
        context->ok = false;
    }
    if (operand || !context->summary)
        print_blocks(context, total, path);
    return total;
}

COREUTIL_COMMAND(du)
{
    DuContext context = {0};
    context.ok = true;
    int option;
    while ((option = cu_getopt(argc, argv, "askc", synopsis)) != -1) {
        if (option == 'a')
            context.all = true;
        else if (option == 's')
            context.summary = true;
        else if (option == 'k')
            context.kilobytes = true;
        else
            context.total = true;
    }

    uint64_t total = 0;
    if (optind == argc) {
        total = disk_usage(".", &context, 0, true);
    } else {
        for (int i = optind; i < argc; i++) {
            const uint64_t blocks = disk_usage(argv[i], &context, 0, true);
            if (UINT64_MAX - total >= blocks) {
                total += blocks;
            } else {
                total = UINT64_MAX;
                errno = EOVERFLOW;
                cu_fail("total");
                context.ok = false;
            }
        }
    }
    if (context.total)
        print_blocks(&context, total, "total");
    if (cu_write_all(STDOUT_FILENO, context.out.data, context.out.size) != CU_COPY_OK) {
        cu_fail("stdout");
        context.ok = false;
    }
    free(context.out.data);
    return context.ok ? 0 : 1;
}
