#include <kernel/fs/storage_guard.h>
#include <kernel/fs/vfs.h>
#include <kernel/fs/volume.h>
#include <kernel/ktest.h>
#include <libk/kstring.h>
#include <uapi/errno.h>

static Mount *find_test_mount(const char *path)
{
    for (Mount *mount = vfs_get_mounts(); mount; mount = mount->next) {
        if (kstring::strcmp(mount->path, path) == 0)
            return mount;
    }
    return nullptr;
}

KTEST(user_layout_boot_directories_and_canonical_home)
{
    static constexpr const char *directories[] = {
        "/Library",
        "/Applications",
        "/Volumes",
        "/private",
        "/private/tmp",
        "/private/var",
        "/Users/root",
        "/Users/root/Desktop",
        "/Users/root/Documents",
        "/Users/root/Downloads",
        "/Users/root/Library",
        "/Users/root/Movies",
        "/Users/root/Music",
        "/Users/root/Pictures",
        "/Users/root/Public",
    };

    for (const char *path : directories) {
        struct stat st = {};
        KTEST_EXPECT(vfs_stat(path, &st) == 0);
        KTEST_EXPECT(S_ISDIR(st.st_mode));
    }

    struct stat st = {};
    KTEST_EXPECT(vfs_stat("/vol", &st) != 0);
    Mount *tmp = find_test_mount("/tmp");
    KTEST_EXPECT(tmp != nullptr);
    KTEST_EXPECT((tmp->flags & VFS_MOUNT_FLAG_STORAGE_GUARDED) == 0);
    KTEST_EXPECT(find_test_mount("/private/tmp") == nullptr);
}

KTEST(user_layout_alias_identity_and_single_data_volume)
{
    Mount *data = find_test_mount("/data");
    Mount *users = find_test_mount("/Users");
    Mount *root = find_test_mount("/");
    VolumeInfo volumes[16];
    const int count = volume_list(volumes, 16);
    KTEST_EXPECT(count >= 0);

    int system_data_count = 0;
    int users_alias_count = 0;
    int legacy_vol_count = 0;
    int matching_source_count = 0;
    const char *data_source = nullptr;
    for (int i = 0; i < count; i++) {
        if ((volumes[i].flags & VOLUME_FLAG_SYSTEM_DATA) != 0) {
            system_data_count++;
            data_source = volumes[i].source_device;
        }
        if (kstring::strcmp(volumes[i].mount_path, "/Users") == 0)
            users_alias_count++;
        if (kstring::strcmp(volumes[i].mount_path, "/vol") == 0 ||
            kstring::strncmp(volumes[i].mount_path, "/vol/", 5) == 0)
            legacy_vol_count++;
    }
    if (data_source) {
        for (int i = 0; i < count; i++) {
            if (kstring::strcmp(volumes[i].source_device, data_source) == 0)
                matching_source_count++;
        }
    }

    const bool shared_live_root = data && root && data_source && kstring::strcmp(root->source, data_source) == 0;
    KTEST_EXPECT_EQ(system_data_count, data ? 1 : 0);
    KTEST_EXPECT_EQ(users_alias_count, 0);
    KTEST_EXPECT_EQ(legacy_vol_count, 0);
    KTEST_EXPECT_EQ(matching_source_count, data ? (shared_live_root ? 2 : 1) : 0);

    if (!data) {
        KTEST_EXPECT(users == nullptr);
        struct stat st = {};
        KTEST_EXPECT(vfs_stat("/Users/root", &st) == 0);
        return;
    }

    KTEST_EXPECT(users != nullptr);
    KTEST_EXPECT((data->flags & VFS_MOUNT_FLAG_STORAGE_GUARDED) != 0);
    KTEST_EXPECT((users->flags & VFS_MOUNT_FLAG_STORAGE_GUARDED) != 0);
    KTEST_EXPECT(users->root != data->root);

    VNode *alias = vfs_lookup_vnode("/Users");
    VNode *direct = vfs_lookup_vnode("/data/Users");
    const bool same_directory = alias && direct && alias == users->root && direct->inode_id == users->root->inode_id &&
                                direct->ops == users->root->ops;
    if (alias)
        vfs_close_vnode(alias);
    if (direct)
        vfs_close_vnode(direct);
    KTEST_EXPECT(same_directory);

    struct stat direct_home = {};
    struct stat alias_home = {};
    KTEST_EXPECT(vfs_stat("/data/Users/root/Documents", &direct_home) == 0);
    KTEST_EXPECT(vfs_stat("/Users/root/Documents", &alias_home) == 0);
    KTEST_EXPECT_EQ(direct_home.st_dev, alias_home.st_dev);
    KTEST_EXPECT_EQ(direct_home.st_ino, alias_home.st_ino);
}

KTEST(user_layout_storage_guard_covers_alias_but_not_fallback)
{
    Mount *data = find_test_mount("/data");
    Mount *users = find_test_mount("/Users");
    const uint32_t previous_mode = storage_get_mode();
    struct stat st = {};

    storage_set_mode(STORAGE_MODE_WRITABLE);
    const int writable_result = vfs_stat("/Users/root", &st);
    storage_set_mode(STORAGE_MODE_OFF);
    const int off_users_result = vfs_stat("/Users/root", &st);
    const int off_data_result = vfs_stat("/data", &st);
    storage_set_mode(STORAGE_MODE_READ_ONLY);
    const int readonly_result = vfs_stat("/Users/root", &st);
    const int readonly_mkdir_result = vfs_mkdir("/Users/root/.ktest-storage-guard", 0755);
    storage_set_mode(previous_mode);

    KTEST_EXPECT_EQ(writable_result, 0);
    if (data && users) {
        KTEST_EXPECT_EQ(off_users_result, -EACCES);
        KTEST_EXPECT_EQ(off_data_result, -EACCES);
        KTEST_EXPECT_EQ(readonly_result, 0);
        KTEST_EXPECT_EQ(readonly_mkdir_result, -EROFS);
    } else {
        KTEST_EXPECT_EQ(off_users_result, 0);
        KTEST_EXPECT_EQ(readonly_result, 0);
        KTEST_EXPECT_EQ(readonly_mkdir_result, 0);
        KTEST_EXPECT(vfs_rmdir("/Users/root/.ktest-storage-guard") == 0);
    }
}
