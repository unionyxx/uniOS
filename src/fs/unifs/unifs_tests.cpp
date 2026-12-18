#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <libk/kstring.h>
#include <uapi/errno.h>

#ifndef O_CREAT
#define O_CREAT 0x40
#endif
#ifndef O_RDWR
#define O_RDWR 2
#endif
#ifndef SEEK_SET
#define SEEK_SET 0
#endif

static bool unifs_root_active()
{
    int err = 0;
    VNode *root = vfs_lookup_vnode_ex("/", &err);
    const bool active = root && root->ops == &unifs_dir_ops;
    if (root)
        vfs_close_vnode(root);
    return active;
}

// The uniFS RAM overlay must zero the gap a sparse write (seek past EOF +
// write) leaves behind: the gap becomes readable file data, and without the
// zeroing it disclosed kernel heap contents to userspace.
KTEST(unifs_sparse_write_zeroes_gap)
{
    if (!unifs_root_active())
        return;
    // Pre-dirty the heap so the RAM file's realloc reuses a block with a
    // known non-zero pattern (fresh PMM frames are zeroed and would hide the
    // bug).
    uint8_t *dirty = static_cast<uint8_t *>(malloc(64 * 1024));
    KTEST_EXPECT(dirty != nullptr);
    kstring::memset(dirty, 0xAA, 64 * 1024);
    free(dirty);

    const char *path = "/sparse_gap_test";
    int fd = static_cast<int>(vfs_open(path, O_CREAT | O_RDWR, 0));
    KTEST_EXPECT(fd >= 0);
    if (fd < 0)
        return;

    int64_t w = vfs_write(fd, "HEAD", 4);
    KTEST_EXPECT_EQ(w, 4);

    int64_t sk = vfs_seek(fd, 5000, SEEK_SET);
    KTEST_EXPECT_EQ(sk, 5000);
    w = vfs_write(fd, "TAIL", 4);
    KTEST_EXPECT_EQ(w, 4);

    // Flush to the RAM overlay: close purges the page cache for the file.
    KTEST_EXPECT_EQ(vfs_close(fd), 0);

    // Reopen and read the gap back from uniFS itself (cache was purged).
    fd = static_cast<int>(vfs_open(path, O_RDWR, 0));
    KTEST_EXPECT(fd >= 0);
    if (fd < 0) {
        vfs_unlink(path);
        return;
    }

    uint8_t buf[5008];
    int64_t r = vfs_read(fd, buf, sizeof(buf));
    // File size is 5004 (HEAD at 0..4, TAIL at 5000..5004).
    KTEST_EXPECT_EQ(r, 5004);
    if (r == 5004) {
        KTEST_EXPECT_EQ(buf[0], 'H');
        KTEST_EXPECT_EQ(buf[3], 'D');
        KTEST_EXPECT_EQ(buf[5000], 'T');
        KTEST_EXPECT_EQ(buf[5003], 'L');
        for (size_t i = 4; i < 5000; i++) {
            if (buf[i] != 0) {
                KTEST_EXPECT_EQ(buf[i], 0);
                break;
            }
        }
    }

    vfs_close(fd);
    KTEST_EXPECT_EQ(vfs_unlink(path), 0);
}

// The image records no mode bits, so a file's mode follows its content: a
// program carries the execute bits and nothing else does. Files of the image
// and files written at runtime are judged the same way.
KTEST(unifs_mode_follows_content)
{
    if (!unifs_root_active())
        return;
    struct stat info;
    const int passwd_stat = vfs_stat("/etc/passwd", &info);
    KTEST_EXPECT_EQ(passwd_stat, 0);
    if (passwd_stat == 0)
        KTEST_EXPECT_EQ(info.st_mode & 07777, 0644);
    const int init_stat = vfs_stat("/bin/init.elf", &info);
    KTEST_EXPECT_EQ(init_stat, 0);
    if (init_stat == 0)
        KTEST_EXPECT_EQ(info.st_mode & 07777, 0755);

    static const uint8_t header[8] = {0x7F, 'E', 'L', 'F', 2, 1, 1, 0};
    const int text = static_cast<int>(vfs_open("/unifs_text_mode", O_CREAT | O_RDWR, 0));
    const int program = static_cast<int>(vfs_open("/unifs_program_mode", O_CREAT | O_RDWR, 0));
    const int script = static_cast<int>(vfs_open("/unifs_script_mode", O_CREAT | O_RDWR, 0));
    KTEST_EXPECT(text >= 0 && program >= 0 && script >= 0);
    if (text >= 0 && program >= 0 && script >= 0) {
        static const char shebang[] = "#!/bin/uosh\n";
        KTEST_EXPECT_EQ(vfs_write(text, "not a program", 13), 13);
        KTEST_EXPECT_EQ(vfs_write(program, header, sizeof(header)), static_cast<int64_t>(sizeof(header)));
        KTEST_EXPECT_EQ(vfs_write(script, shebang, sizeof(shebang) - 1), static_cast<int64_t>(sizeof(shebang) - 1));
    }
    if (text >= 0)
        KTEST_EXPECT_EQ(vfs_close(text), 0);
    if (program >= 0)
        KTEST_EXPECT_EQ(vfs_close(program), 0);
    if (script >= 0)
        KTEST_EXPECT_EQ(vfs_close(script), 0);

    // Every lookup builds the node again and decides the mode from the content.
    const int text_stat = vfs_stat("/unifs_text_mode", &info);
    KTEST_EXPECT_EQ(text_stat, 0);
    if (text_stat == 0)
        KTEST_EXPECT_EQ(info.st_mode & 07777, 0644);
    const int program_stat = vfs_stat("/unifs_program_mode", &info);
    KTEST_EXPECT_EQ(program_stat, 0);
    if (program_stat == 0)
        KTEST_EXPECT_EQ(info.st_mode & 07777, 0755);
    const int script_stat = vfs_stat("/unifs_script_mode", &info);
    KTEST_EXPECT_EQ(script_stat, 0);
    if (script_stat == 0)
        KTEST_EXPECT_EQ(info.st_mode & 07777, 0755);
    const int config_stat = vfs_stat("/etc/uosh.rc", &info);
    KTEST_EXPECT_EQ(config_stat, 0);
    if (config_stat == 0)
        KTEST_EXPECT_EQ(info.st_mode & 07777, 0644);

    KTEST_EXPECT_EQ(vfs_unlink("/unifs_text_mode"), 0);
    KTEST_EXPECT_EQ(vfs_unlink("/unifs_program_mode"), 0);
    KTEST_EXPECT_EQ(vfs_unlink("/unifs_script_mode"), 0);
}

// A file written into the overlay keeps the times it is given across
// lookups, and its content-derived mode can only be confirmed. A file of the
// boot image has no stored form to change.
KTEST(unifs_setattr_keeps_times_of_written_files)
{
    if (!unifs_root_active())
        return;
    const int fd = vfs_open("/unifs_times", O_CREAT | O_RDWR, 0);
    KTEST_EXPECT(fd >= 0);
    if (fd < 0)
        return;
    KTEST_EXPECT_EQ(vfs_write(fd, "not a program", 13), 13);
    KTEST_EXPECT_EQ(vfs_close(fd), 0);

    int err = 0;
    VNode *file = vfs_lookup_vnode_ex("/unifs_times", &err);
    KTEST_EXPECT(file != nullptr);
    if (!file) {
        vfs_unlink("/unifs_times");
        return;
    }
    VfsAttrs attrs = {0, 111, 222};
    KTEST_EXPECT_EQ(file->ops->setattr(file, &attrs, VFS_ATTR_ATIME | VFS_ATTR_MTIME), 0);
    KTEST_EXPECT_EQ(file->mtime, 222);
    vfs_close_vnode(file);

    // A fresh lookup reads the stored times back.
    file = vfs_lookup_vnode_ex("/unifs_times", &err);
    KTEST_EXPECT(file != nullptr);
    if (file) {
        KTEST_EXPECT_EQ(file->mtime, 222);
        KTEST_EXPECT_EQ(file->atime, 111);
        attrs.mode = 0644;
        KTEST_EXPECT_EQ(file->ops->setattr(file, &attrs, VFS_ATTR_MODE), 0);
        attrs.mode = 0755;
        KTEST_EXPECT_EQ(file->ops->setattr(file, &attrs, VFS_ATTR_MODE), -EPERM);
        vfs_close_vnode(file);
    }

    VNode *image = vfs_lookup_vnode_ex("/etc/passwd", &err);
    KTEST_EXPECT(image != nullptr);
    if (image) {
        attrs.mode = 0644;
        KTEST_EXPECT_EQ(image->ops->setattr(image, &attrs, VFS_ATTR_MODE), -EROFS);
        vfs_close_vnode(image);
    }
    KTEST_EXPECT_EQ(vfs_unlink("/unifs_times"), 0);
}
