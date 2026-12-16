#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vmm.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/syscall.h>
#include <kernel/user_ptr.h>
#include <libk/kstring.h>
#include <sys/mman.h>
#include <uapi/errno.h>

extern "C" uint64_t sys_mmap_impl(uint64_t length, uint64_t prot, uint64_t map_flags, int fd, uint64_t offset);
extern "C" int64_t sys_mprotect(void *addr, size_t len, int prot);
extern "C" int64_t sys_ftruncate(int fd, uint64_t size);

namespace {

constexpr const char *k_path = "/file-mmap-test.bin";
constexpr size_t k_file_bytes = 2 * 4096 + 128;
constexpr size_t k_map_bytes = 3 * 4096;

static int64_t pread_fd(int fd, void *buf, uint64_t size, uint64_t offset)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    const int64_t result = vfs_file_pread(file, buf, size, static_cast<int64_t>(offset));
    file_release(file);
    return result;
}

#define FILE_VM_CHECK(cond)                                                                                            \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            ktest_record_failure(#cond, __FILE__, __LINE__);                                                           \
            goto cleanup;                                                                                              \
        }                                                                                                              \
    } while (0)

} // namespace

KTEST(file_mmap_shared_private_and_lifetime)
{
    Process *p = process_get_current();
    if (!p) {
        ktest_record_failure("p != nullptr", __FILE__, __LINE__);
        return;
    }
    if (!p->page_table)
        p->page_table = vmm_get_kernel_pml4();

    int fd = -1;
    int shared_fd = -1;
    int private_fd = -1;
    int readonly_fd = -1;
    int dir_fd = -1;
    uint8_t *image = nullptr;
    uint64_t shared = 0;
    uint64_t shared_alias = 0;
    uint64_t private_map = 0;
    uint64_t readonly_map = 0;
    bool shared_alias_middle_mapped = false;
    uint64_t shared_phys = 0;
    uint8_t first = 0;
    uint8_t second = 0;
    uint8_t third = 0;
    uint8_t tail = 1;
    uint8_t readback = 0;

    (void)vfs_unlink(k_path);
    fd = vfs_open(k_path, O_CREAT | O_RDWR);
    FILE_VM_CHECK(fd >= 0);

    image = static_cast<uint8_t *>(malloc(k_file_bytes));
    FILE_VM_CHECK(image != nullptr);
    for (size_t i = 0; i < k_file_bytes; i++)
        image[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
    FILE_VM_CHECK(vfs_write(fd, image, k_file_bytes) == static_cast<int64_t>(k_file_bytes));

    shared = sys_mmap_impl(k_map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    FILE_VM_CHECK(static_cast<int64_t>(shared) > 0);
    FILE_VM_CHECK(vfs_close(fd) == 0);
    fd = -1;

    // The reservation carries no eager PTEs. Its vnode and file data remain
    // alive even though the only descriptor was closed before the first fault.
    for (uint64_t page = 0; page < k_map_bytes; page += 4096)
        FILE_VM_CHECK(vmm_virt_to_phys_in(p->page_table, shared + page) == 0);

    KSTAC();
    first = *reinterpret_cast<volatile uint8_t *>(shared);
    second = *reinterpret_cast<volatile uint8_t *>(shared + 4096);
    third = *reinterpret_cast<volatile uint8_t *>(shared + 8192);
    tail = *reinterpret_cast<volatile uint8_t *>(shared + k_file_bytes);
    KCLAC();
    FILE_VM_CHECK(first == image[0]);
    FILE_VM_CHECK(second == image[4096]);
    FILE_VM_CHECK(third == image[8192]);
    FILE_VM_CHECK(tail == 0);
    FILE_VM_CHECK((vmm_get_page_flags_in(p->page_table, shared) & PTE_WRITABLE) == 0);

    // A shared store first marks the cache dirty, then becomes visible to
    // positioned reads and to a separate mapping of the reopened file.
    KSTAC();
    *reinterpret_cast<volatile uint8_t *>(shared) = 0xA5;
    *reinterpret_cast<volatile uint8_t *>(shared + 4096) = 0x5A;
    KCLAC();
    shared_phys = vmm_virt_to_phys_in(p->page_table, shared);
    FILE_VM_CHECK(shared_phys != 0);
    FILE_VM_CHECK((vmm_get_page_flags_in(p->page_table, shared) & PTE_WRITABLE) != 0);

    shared_fd = vfs_open(k_path, O_RDWR);
    FILE_VM_CHECK(shared_fd >= 0);
    FILE_VM_CHECK(pread_fd(shared_fd, &readback, 1, 0) == 1);
    FILE_VM_CHECK(readback == 0xA5);
    FILE_VM_CHECK(pread_fd(shared_fd, &readback, 1, 4096) == 1);
    FILE_VM_CHECK(readback == 0x5A);

    shared_alias = sys_mmap_impl(k_map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shared_fd, 0);
    FILE_VM_CHECK(static_cast<int64_t>(shared_alias) > 0);
    shared_alias_middle_mapped = true;
    // mprotect must accept completely nonpresent file mappings.
    FILE_VM_CHECK(sys_mprotect(reinterpret_cast<void *>(shared_alias), 4096, PROT_READ | PROT_WRITE) == 0);
    KSTAC();
    first = *reinterpret_cast<volatile uint8_t *>(shared_alias);
    KCLAC();
    FILE_VM_CHECK(first == 0xA5);
    FILE_VM_CHECK(vmm_virt_to_phys_in(p->page_table, shared_alias) == shared_phys);

    // A private writer gets a COW copy; neither the shared mapping nor the
    // file's positioned-read view changes.
    private_fd = vfs_open(k_path, O_RDWR);
    FILE_VM_CHECK(private_fd >= 0);
    private_map = sys_mmap_impl(4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, private_fd, 0);
    FILE_VM_CHECK(static_cast<int64_t>(private_map) > 0);
    KSTAC();
    first = *reinterpret_cast<volatile uint8_t *>(private_map);
    *reinterpret_cast<volatile uint8_t *>(private_map) = 0xC3;
    KCLAC();
    FILE_VM_CHECK(first == 0xA5);
    KSTAC();
    first = *reinterpret_cast<volatile uint8_t *>(shared);
    KCLAC();
    FILE_VM_CHECK(first == 0xA5);
    FILE_VM_CHECK(pread_fd(shared_fd, &readback, 1, 0) == 1);
    FILE_VM_CHECK(readback == 0xA5);

    // Interior unmap preserves the right-hand VMA's file offset. The third
    // page still resolves to the original file's third page.
    FILE_VM_CHECK(munmap_process_range(p, shared_alias + 4096, 4096));
    shared_alias_middle_mapped = false;
    KSTAC();
    third = *reinterpret_cast<volatile uint8_t *>(shared_alias + 8192);
    *reinterpret_cast<volatile uint8_t *>(shared_alias + 8192) = 0x7E;
    KCLAC();
    FILE_VM_CHECK(third == image[8192]);
    FILE_VM_CHECK(pread_fd(shared_fd, &readback, 1, 8192) == 1);
    FILE_VM_CHECK(readback == 0x7E);

    FILE_VM_CHECK(sys_ftruncate(shared_fd, 0) == -EBUSY);

    readonly_fd = vfs_open(k_path, O_RDONLY);
    FILE_VM_CHECK(readonly_fd >= 0);
    readonly_map = sys_mmap_impl(4096, PROT_READ, MAP_SHARED, readonly_fd, 0);
    FILE_VM_CHECK(static_cast<int64_t>(readonly_map) > 0);
    FILE_VM_CHECK(sys_mprotect(reinterpret_cast<void *>(readonly_map), 4096, PROT_READ | PROT_WRITE) == -EACCES);

    dir_fd = vfs_open("/", O_RDONLY);
    FILE_VM_CHECK(dir_fd >= 0);
    FILE_VM_CHECK(static_cast<int64_t>(sys_mmap_impl(4096, PROT_READ, MAP_SHARED, dir_fd, 0)) == -ENODEV);
    FILE_VM_CHECK(static_cast<int64_t>(sys_mmap_impl(4096, PROT_READ, MAP_SHARED, shared_fd, UINT64_MAX - 4095)) ==
                  -EINVAL);

cleanup:
    if (dir_fd >= 0)
        (void)vfs_close(dir_fd);
    if (static_cast<int64_t>(readonly_map) > 0)
        (void)munmap_process_range(p, readonly_map, 4096);
    if (readonly_fd >= 0)
        (void)vfs_close(readonly_fd);
    if (static_cast<int64_t>(private_map) > 0)
        (void)munmap_process_range(p, private_map, 4096);
    if (private_fd >= 0)
        (void)vfs_close(private_fd);
    if (static_cast<int64_t>(shared_alias) > 0) {
        (void)munmap_process_range(p, shared_alias, 4096);
        (void)munmap_process_range(p, shared_alias + 8192, 4096);
        if (shared_alias_middle_mapped)
            (void)munmap_process_range(p, shared_alias + 4096, 4096);
    }
    if (static_cast<int64_t>(shared) > 0)
        (void)munmap_process_range(p, shared, k_map_bytes);
    if (shared_fd >= 0)
        (void)vfs_close(shared_fd);
    if (fd >= 0)
        (void)vfs_close(fd);

    if (shared_phys && pmm_get_refcount(reinterpret_cast<void *>(shared_phys)) != 1)
        ktest_record_failure("cache page returned to its base reference", __FILE__, __LINE__);
    vfs_sync();
    (void)vfs_unlink(k_path);
    if (image)
        free(image);
}

#undef FILE_VM_CHECK
