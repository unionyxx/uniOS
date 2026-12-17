#include <boot/boot_info.h>
#include <drivers/class/hid/input.h>
#include <drivers/rtc/rtc.h>
#include <drivers/sound/sound.h>
#include <drivers/video/display.h>
#include <drivers/video/framebuffer.h>
#include <kernel/arch/x86_64/serial.h>
#include <kernel/cpu.h>
#include <kernel/debug.h>
#include <kernel/elf.h>
#include <kernel/event.h>
#include <kernel/fs/memfd.h>
#include <kernel/fs/pipe.h>
#include <kernel/fs/storage_guard.h>
#include <kernel/fs/unifs.h>
#include <kernel/fs/vfs.h>
#include <kernel/fs/volume.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vma.h>
#include <kernel/mm/vmm.h>
#include <kernel/net/dhcp.h>
#include <kernel/net/dns.h>
#include <kernel/net/icmp.h>
#include <kernel/net/net.h>
#include <kernel/net/sockfd.h>
#include <kernel/net/tcp.h>
#include <kernel/net/udp.h>
#include <kernel/panic.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/sync/epoll.h>
#include <kernel/sync/futex.h>
#include <kernel/sync/spinlock.h>
#include <kernel/syscall.h>
#include <kernel/time/posix_time.h>
#include <kernel/time/timer.h>
#include <kernel/time/wallclock.h>
#include <kernel/user_ptr.h>
#include <libk/kstd.h>
#include <libk/kstring.h>
#include <stddef.h>
#include <uapi/errno.h>
#include <uapi/input.h>
#include <uapi/signal.h>
#include <uapi/sound.h>
#include <uapi/tcb.h>
#include <uapi/uio.h>

using kstd::unique_ptr;
using kstring::string_view;

extern "C" void enter_user_mode(uint64_t entry_point, uint64_t user_stack);
extern bool display_buffer_set_wm_access(DisplayBufferHandle handle, bool allow);
extern bool display_import_surface(uint64_t owner_pid, const DisplaySurfaceImport &request,
                                   DisplaySurface *out_surface);

static constexpr uint64_t USER_STACK_TOP = 0x0000700000000000ULL;

static bool syscall_caller_is_root()
{
    Process *p = process_get_current();
    return p && __atomic_load_n(&p->uid, __ATOMIC_ACQUIRE) == 0;
}

struct ShmBlock
{
    uint64_t phys_addr;
    size_t size;
    uint64_t owner_pid;
    bool used;
};
static ShmBlock g_shm_blocks[64] = {};
static Spinlock g_shm_lock = SPINLOCK_INIT;
static constexpr uint64_t SHM_BASE = 0x300000000ULL;
static constexpr uint64_t SHM_SLOT_SIZE = 0x1000000ULL;

uint64_t shm_slot_address(int id)
{
    return SHM_BASE + (uint64_t)((uint32_t)id) * SHM_SLOT_SIZE;
}

#ifdef DEBUG
// ktest fault-injection + observability hooks (debug builds only). The PMM
// itself stays free of test hooks; the mmap map path checks the counters at
// its own allocation sites.
// Arm the Nth pmm frame allocation inside the SYS_MMAP install path to fail.
uint64_t g_mmap_debug_fail_after = 0;
// Frames handed to futex_notify_freed_frames by the rollback/OOM paths here.
uint64_t g_mmap_debug_notify_frames = 0;
// Last completed rollback phase: 1 = PTEs cleared under the vma lock,
// 2 = lock released + range invalidated, 3 = waiters notified, 4 = frames
// released. A completed rollback must read 4.
uint64_t g_mmap_debug_rollback_seq = 0;
// Force munmap's heap journal allocation to fail so the zero-allocation
// fallback path runs.
uint64_t g_munmap_debug_oom = 0;
#endif

#define STDIN_FD 0
#define STDOUT_FD 1
#define STDERR_FD 2

// A socket address in kernel memory, whatever its family: 128 bytes cover
// every family's layout.
struct SockAddrBuffer
{
    uint8_t bytes[128];
};

// Copies a socket address in. Returns its length, or -errno.
[[nodiscard]] static int64_t copy_sockaddr_in(uint64_t user_addr, uint64_t len, SockAddrBuffer *out)
{
    if (len == 0 || len > sizeof(out->bytes))
        return -EINVAL;
    if (!validate_user_ptr(reinterpret_cast<const void *>(user_addr), static_cast<size_t>(len), false))
        return -EFAULT;
    KSTAC();
    const bool copied =
        safe_copy_from_user(out->bytes, reinterpret_cast<const void *>(user_addr), static_cast<size_t>(len));
    KCLAC();
    return copied ? static_cast<int64_t>(len) : -EFAULT;
}

// Reads the caller's value-result address length: the room in the caller's
// buffer. A null pointer means no address is wanted at all.
[[nodiscard]] static int64_t copy_socklen_in(uint64_t user_len_ptr, socklen_t *room)
{
    *room = 0;
    if (!user_len_ptr)
        return 0;
    if (!validate_user_ptr(reinterpret_cast<void *>(user_len_ptr), sizeof(*room), true))
        return -EFAULT;
    KSTAC();
    const bool copied = safe_copy_from_user(room, reinterpret_cast<const void *>(user_len_ptr), sizeof(*room));
    KCLAC();
    return copied ? 0 : -EFAULT;
}

// Writes an address back: as much of it as the caller's buffer (room bytes)
// holds, then the address's full size.
static int64_t copy_sockaddr_out(uint64_t user_addr, uint64_t user_len_ptr, const SockAddrBuffer *addr, socklen_t room,
                                 socklen_t size)
{
    if (user_len_ptr) {
        KSTAC();
        const bool ok = safe_copy_to_user(reinterpret_cast<void *>(user_len_ptr), &size, sizeof(size));
        KCLAC();
        if (!ok)
            return -EFAULT;
    }
    const socklen_t copy = room < size ? room : size;
    if (user_addr && copy != 0) {
        if (!validate_user_ptr(reinterpret_cast<void *>(user_addr), copy, true))
            return -EFAULT;
        KSTAC();
        const bool ok = safe_copy_to_user(reinterpret_cast<void *>(user_addr), addr->bytes, copy);
        KCLAC();
        if (!ok)
            return -EFAULT;
    }
    return 0;
}

// One send call: the payload crosses the user boundary once, into a bounce
// buffer, and the stack never reads user memory.
[[nodiscard]] static int64_t socket_sendto(int fd, uint64_t user_buf, uint64_t len, int flags, uint64_t user_dest,
                                           uint64_t dest_len)
{
    SockAddrBuffer dest = {};
    const struct sockaddr *dest_ptr = nullptr;
    if (user_dest) {
        const int64_t copied = copy_sockaddr_in(user_dest, dest_len, &dest);
        if (copied < 0)
            return copied;
        dest_ptr = reinterpret_cast<const struct sockaddr *>(dest.bytes);
        dest_len = static_cast<uint64_t>(copied);
    }

    // The stacks take a 16-bit length; a larger request is a partial send.
    if (len > 65535)
        len = 65535;
    if (len == 0)
        return sockfd_sendto(fd, "", 0, flags, dest_ptr, static_cast<socklen_t>(dest_len));
    if (!validate_user_ptr(reinterpret_cast<const void *>(user_buf), static_cast<size_t>(len), false))
        return -EFAULT;

    auto *bounce = static_cast<uint8_t *>(malloc(static_cast<size_t>(len)));
    if (!bounce)
        return -ENOMEM;
    KSTAC();
    const bool copied = safe_copy_from_user(bounce, reinterpret_cast<const void *>(user_buf), static_cast<size_t>(len));
    KCLAC();
    if (!copied) {
        free(bounce);
        return -EFAULT;
    }
    const int64_t sent =
        sockfd_sendto(fd, bounce, static_cast<size_t>(len), flags, dest_ptr, static_cast<socklen_t>(dest_len));
    free(bounce);
    return sent;
}

// One receive call into a bounce buffer, then out to the caller.
[[nodiscard]] static int64_t socket_recvfrom(int fd, uint64_t user_buf, uint64_t len, int flags, uint64_t user_source,
                                             uint64_t user_source_len)
{
    if (len > 65535)
        len = 65535;
    if (!validate_user_ptr(reinterpret_cast<void *>(user_buf), static_cast<size_t>(len ? len : 1), true))
        return -EFAULT;

    socklen_t room = 0;
    int64_t r = copy_socklen_in(user_source_len, &room);
    if (r < 0)
        return r;
    const socklen_t caller_room = room;
    SockAddrBuffer source = {};

    auto *bounce = static_cast<uint8_t *>(malloc(static_cast<size_t>(len ? len : 1)));
    if (!bounce)
        return -ENOMEM;
    r = sockfd_recvfrom(fd, bounce, static_cast<size_t>(len), flags,
                        user_source ? reinterpret_cast<struct sockaddr *>(source.bytes) : nullptr,
                        user_source ? &room : nullptr);
    if (r > 0) {
        const size_t copied = static_cast<uint64_t>(r) < len ? static_cast<size_t>(r) : static_cast<size_t>(len);
        KSTAC();
        const bool ok = safe_copy_to_user(reinterpret_cast<void *>(user_buf), bounce, copied);
        KCLAC();
        if (!ok)
            r = -EFAULT;
    }
    free(bounce);
    if (r < 0)
        return r;
    if (user_source) {
        const int64_t copied_out = copy_sockaddr_out(user_source, user_source_len, &source, caller_room, room);
        if (copied_out < 0)
            return copied_out;
    }
    return r; // bytes received
}

struct SocketMessageStorage
{
    msghdr msg;
    iovec *iov;
    uint8_t *payload;
    uint8_t *control;
    size_t payload_size;
};

static void socket_message_free(SocketMessageStorage *storage)
{
    free(storage->iov);
    free(storage->payload);
    free(storage->control);
}

// Deep-copy a message and every buffer the backend can reach. Payloads are
// bounded like sendto/recvfrom; ancillary data has a small independent cap.
[[nodiscard]] static int64_t socket_message_load(uint64_t user_msg, bool sending, SocketMessageStorage *storage)
{
    kstring::zero_memory(storage, sizeof(*storage));
    if (!validate_user_ptr(reinterpret_cast<void *>(user_msg), sizeof(msghdr), !sending))
        return -EFAULT;
    KSTAC();
    const bool copied = safe_copy_from_user(&storage->msg, reinterpret_cast<const void *>(user_msg), sizeof(msghdr));
    KCLAC();
    if (!copied)
        return -EFAULT;
    if (storage->msg.msg_iovlen > 1024 || storage->msg.msg_controllen > 4096)
        return -EINVAL;
    if ((storage->msg.msg_iovlen != 0 && !storage->msg.msg_iov) ||
        (storage->msg.msg_controllen != 0 && !storage->msg.msg_control))
        return -EFAULT;

    if (storage->msg.msg_iovlen != 0) {
        const size_t bytes = storage->msg.msg_iovlen * sizeof(iovec);
        storage->iov = static_cast<iovec *>(malloc(bytes));
        if (!storage->iov)
            return -ENOMEM;
        if (!validate_user_ptr(storage->msg.msg_iov, bytes, false)) {
            socket_message_free(storage);
            return -EFAULT;
        }
        KSTAC();
        const bool iov_copied = safe_copy_from_user(storage->iov, storage->msg.msg_iov, bytes);
        KCLAC();
        if (!iov_copied) {
            socket_message_free(storage);
            return -EFAULT;
        }
    }

    size_t total = 0;
    for (size_t i = 0; i < storage->msg.msg_iovlen; i++) {
        const size_t len = storage->iov[i].iov_len;
        if (total <= 65535) {
            const size_t used = len < 65535 - total ? len : 65535 - total;
            if (used != 0 && !validate_user_ptr(storage->iov[i].iov_base, used, !sending)) {
                socket_message_free(storage);
                return -EFAULT;
            }
        }
        total = len > 65535 - total ? 65535 : total + len;
    }
    storage->payload_size = total;
    storage->payload = static_cast<uint8_t *>(malloc(total != 0 ? total : 1));
    if (!storage->payload) {
        socket_message_free(storage);
        return -ENOMEM;
    }

    if (sending) {
        size_t done = 0;
        for (size_t i = 0; i < storage->msg.msg_iovlen && done < total; i++) {
            const size_t chunk = storage->iov[i].iov_len < total - done ? storage->iov[i].iov_len : total - done;
            KSTAC();
            const bool ok = safe_copy_from_user(storage->payload + done, storage->iov[i].iov_base, chunk);
            KCLAC();
            if (!ok) {
                socket_message_free(storage);
                return -EFAULT;
            }
            done += chunk;
        }
    }

    if (storage->msg.msg_controllen != 0) {
        storage->control = static_cast<uint8_t *>(malloc(storage->msg.msg_controllen));
        if (!storage->control) {
            socket_message_free(storage);
            return -ENOMEM;
        }
        if (!validate_user_ptr(storage->msg.msg_control, storage->msg.msg_controllen, !sending)) {
            socket_message_free(storage);
            return -EFAULT;
        }
        if (sending) {
            KSTAC();
            const bool ok =
                safe_copy_from_user(storage->control, storage->msg.msg_control, storage->msg.msg_controllen);
            KCLAC();
            if (!ok) {
                socket_message_free(storage);
                return -EFAULT;
            }
        }
    }
    return 0;
}

[[nodiscard]] static int64_t socket_sendmsg(int fd, uint64_t user_msg, int flags)
{
    SocketMessageStorage storage;
    const int64_t loaded = socket_message_load(user_msg, true, &storage);
    if (loaded < 0)
        return loaded;

    SockAddrBuffer address = {};
    const struct sockaddr *dest = nullptr;
    socklen_t dest_len = 0;
    if (storage.msg.msg_name) {
        const int64_t copied =
            copy_sockaddr_in(reinterpret_cast<uint64_t>(storage.msg.msg_name), storage.msg.msg_namelen, &address);
        if (copied < 0) {
            socket_message_free(&storage);
            return copied;
        }
        dest = reinterpret_cast<const struct sockaddr *>(address.bytes);
        dest_len = static_cast<socklen_t>(copied);
    }
    const int64_t result = sockfd_sendmsg(fd, storage.payload, storage.payload_size, flags, dest, dest_len,
                                          storage.control, storage.msg.msg_controllen);
    socket_message_free(&storage);
    return result;
}

[[nodiscard]] static int64_t socket_recvmsg(int fd, uint64_t user_msg, int flags)
{
    SocketMessageStorage storage;
    const int64_t loaded = socket_message_load(user_msg, false, &storage);
    if (loaded < 0)
        return loaded;

    SockAddrBuffer source = {};
    socklen_t source_len = storage.msg.msg_namelen;
    const socklen_t caller_room = source_len;
    size_t control_len = storage.msg.msg_controllen;
    int message_flags = 0;
    int64_t result =
        sockfd_recvmsg(fd, storage.payload, storage.payload_size, flags,
                       storage.msg.msg_name ? reinterpret_cast<struct sockaddr *>(source.bytes) : nullptr,
                       storage.msg.msg_name ? &source_len : nullptr, storage.control, &control_len, &message_flags);
    if (result >= 0) {
        const size_t copied =
            static_cast<uint64_t>(result) < storage.payload_size ? static_cast<size_t>(result) : storage.payload_size;
        size_t done = 0;
        for (size_t i = 0; i < storage.msg.msg_iovlen && done < copied; i++) {
            const size_t chunk = storage.iov[i].iov_len < copied - done ? storage.iov[i].iov_len : copied - done;
            KSTAC();
            const bool ok = safe_copy_to_user(storage.iov[i].iov_base, storage.payload + done, chunk);
            KCLAC();
            if (!ok) {
                result = -EFAULT;
                break;
            }
            done += chunk;
        }
        if (result >= 0 && control_len != 0) {
            KSTAC();
            const bool ok = safe_copy_to_user(storage.msg.msg_control, storage.control, control_len);
            KCLAC();
            if (!ok)
                result = -EFAULT;
        }
        if (result >= 0 && storage.msg.msg_name) {
            const int64_t copied_out = copy_sockaddr_out(reinterpret_cast<uint64_t>(storage.msg.msg_name), 0, &source,
                                                         caller_room, source_len);
            if (copied_out < 0)
                result = copied_out;
        }
        if (result >= 0) {
            storage.msg.msg_namelen = source_len;
            storage.msg.msg_controllen = control_len;
            storage.msg.msg_flags = static_cast<unsigned int>(message_flags);
            KSTAC();
            const bool ok = safe_copy_to_user(reinterpret_cast<void *>(user_msg), &storage.msg, sizeof(msghdr));
            KCLAC();
            if (!ok)
                result = -EFAULT;
        }
    }
    socket_message_free(&storage);
    return result;
}

static uint64_t g_random_state = 0x7F4A7C15D39E2B41ULL;

[[nodiscard]] static uint64_t read_tsc_counter()
{
    uint32_t lo = 0;
    uint32_t hi = 0;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

[[nodiscard]] static bool rdrand64(uint64_t *out)
{
    if (!out || !g_cpu_features.has_rdrand)
        return false;
    for (int i = 0; i < 10; i++) {
        uint64_t value = 0;
        unsigned char ok = 0;
        asm volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(ok));
        if (ok) {
            *out = value;
            return true;
        }
    }
    return false;
}

[[nodiscard]] static uint64_t random_next_u64()
{
    uint64_t hw = 0;
    const bool have_hw = rdrand64(&hw);
    uint64_t x = g_random_state ^ read_tsc_counter() ^ timer_get_ticks() ^ reinterpret_cast<uint64_t>(&g_random_state) ^
                 0x9E3779B97F4A7C15ULL;
    if (have_hw)
        x ^= hw;

    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_random_state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

// Historical names for the shared SMAP guards in <kernel/user_ptr.h>.
#define STAC() KSTAC()
#define CLAC() KCLAC()

[[nodiscard]] static bool checked_mul_size(size_t a, size_t b, size_t *out)
{
    if (!out)
        return false;
    if (a != 0 && b > SIZE_MAX / a)
        return false;
    *out = a * b;
    return true;
}

[[nodiscard]] static bool checked_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    return !__builtin_add_overflow(a, b, out);
}

[[nodiscard]] static bool checked_add_size(size_t a, size_t b, size_t *out)
{
    if (!out || a > SIZE_MAX - b)
        return false;
    *out = a + b;
    return true;
}

[[nodiscard]] static bool round_up_page_size(uint64_t value, size_t *out)
{
    if (!out || value == 0 || value > (uint64_t)SIZE_MAX - 0xFFFULL)
        return false;
    *out = (size_t)((value + 0xFFFULL) & ~0xFFFULL);
    return *out != 0;
}

[[nodiscard]] static size_t validate_user_string(const char *str, size_t max_len)
{
    if (!validate_user_ptr(str, 1, false))
        return static_cast<size_t>(-1);
    STAC();
    for (size_t i = 0; i < max_len; i++) {
        if (i > 0 && ((reinterpret_cast<uint64_t>(str + i)) & 0xFFF) == 0) {
            CLAC();
            if (!validate_user_ptr(str + i, 1, false))
                return static_cast<size_t>(-1);
            STAC();
        }
        if (str[i] == '\0') {
            CLAC();
            return i;
        }
    }
    CLAC();
    return static_cast<size_t>(-1);
}

static bool clip_display_rect(Rect &rect, uint32_t width, uint32_t height)
{
    int64_t x = rect.x;
    int64_t y = rect.y;
    int64_t w = rect.w;
    int64_t h = rect.h;

    if (w <= 0 || h <= 0)
        return false;
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    int64_t max_width = (int64_t)width;
    int64_t max_height = (int64_t)height;
    if (x >= max_width || y >= max_height)
        return false;
    if (x + w > max_width)
        w = max_width - x;
    if (y + h > max_height)
        h = max_height - y;
    if (w <= 0 || h <= 0)
        return false;

    rect.x = (int32_t)x;
    rect.y = (int32_t)y;
    rect.w = (int32_t)w;
    rect.h = (int32_t)h;
    return true;
}

static bool validate_display_buffer_access(const DisplayPresentRequest &request, uint32_t width, uint32_t height)
{
    if (!request.buffer || request.stride == 0)
        return false;

    uint64_t max_words = 0;
    for (uint32_t i = 0; i < request.rect_count; i++) {
        Rect rect = request.rects[i];
        if (!clip_display_rect(rect, width, height))
            continue;

        int64_t src_x = (int64_t)rect.x - request.source_origin_x;
        int64_t src_y = (int64_t)rect.y - request.source_origin_y;
        if (src_x < 0 || src_y < 0)
            return false;

        uint64_t src_right = (uint64_t)src_x + (uint64_t)rect.w;
        uint64_t src_bottom = (uint64_t)src_y + (uint64_t)rect.h;
        if (src_right > request.stride)
            return false;

        uint64_t row_offset = 0;
        uint64_t row_end = 0;
        if (__builtin_mul_overflow(src_bottom - 1u, (uint64_t)request.stride, &row_offset) ||
            __builtin_add_overflow(row_offset, src_right, &row_end)) {
            return false;
        }
        if (row_end > max_words)
            max_words = row_end;
    }

    if (max_words == 0)
        return true;
    if (max_words > (UINT64_MAX / sizeof(uint32_t)))
        return false;
    return validate_user_ptr(request.buffer, (size_t)(max_words * sizeof(uint32_t)), false);
}

[[nodiscard]] static bool copy_string_from_user(const char *user_str, char *kernel_buf, size_t max_len)
{
    size_t len = validate_user_string(user_str, max_len);
    if (len == static_cast<size_t>(-1))
        return false;

    STAC();
    bool ok = safe_copy_from_user(kernel_buf, user_str, len);
    CLAC();
    if (!ok)
        return false;
    kernel_buf[len] = '\0';
    return true;
}

static bool shm_unmap_from_process(Process *p, int id)
{
    if (!p || id < 0 || id >= 64 || !p->page_table)
        return false;

    const uint64_t virt_start = shm_slot_address(id);

    uint64_t sl_flags = spinlock_acquire_irqsave(p->vma_lock_ptr);
    VMA *mapping = vma_find(p->vmalist->head, virt_start);
    if (!mapping || mapping->start != virt_start || mapping->type != VMAType::Shared) {
        spinlock_release_irqrestore(p->vma_lock_ptr, sl_flags);
        return false;
    }

    const uint64_t mapping_start = mapping->start;
    const uint64_t mapping_end = mapping->end;
    VMA *retired = nullptr;
    vma_remove(&p->vmalist->head, mapping_start, mapping_end, &retired);

    // Clear the PTEs under the SAME hold that removed the metadata (fork's
    // clone serializes here and does check-free refcount incs on present
    // leaves); the flush and the refcount drops happen after the unlock,
    // preserving flush-before-frame-release.
    const size_t num_pages = (mapping_end - mapping_start) / 4096;
    uint64_t *phys_list = static_cast<uint64_t *>(malloc(num_pages * sizeof(uint64_t)));
    size_t phys_count = 0;

    for (uint64_t virt = mapping_start; virt < mapping_end; virt += 4096) {
        uint64_t phys = vmm_virt_to_phys_in(p->page_table, virt);
        if (!phys)
            continue;
        vmm_unmap_page_no_flush(p->page_table, virt);
        if (phys_list && phys_count < num_pages)
            phys_list[phys_count++] = phys;
    }
    spinlock_release_irqrestore(p->vma_lock_ptr, sl_flags);

    vmm_invalidate_tlb_range(mapping_start, num_pages);

    if (phys_list) {
        for (size_t i = 0; i < phys_count; i++)
            pmm_refcount_dec(reinterpret_cast<void *>(phys_list[i]));
        free(phys_list);
    }
    vma_free_all(retired);
    return true;
}

bool munmap_process_range(Process *p, uint64_t addr, size_t length)
{
    if (!p || !p->page_table || addr == 0 || length == 0 || (addr & 0xFFFULL) != 0)
        return false;

    if (length > SIZE_MAX - 0xFFFULL)
        return false;
    length = (length + 0xFFFULL) & ~0xFFFULL;
    if (length == 0 || addr > UINT64_MAX - length)
        return false;

    uint64_t sl_flags = spinlock_acquire_irqsave(p->vma_lock_ptr);
    uint64_t end_addr = addr + length;

    // Check for overlap with protected Text or Stack VMAs
    for (VMA *curr = p->vmalist->head; curr; curr = curr->next) {
        if (curr->start < end_addr && curr->end > addr) {
            if (curr->type == VMAType::Text || curr->type == VMAType::Stack ||
                (curr->type == VMAType::File && curr->backing_text)) {
                spinlock_release_irqrestore(p->vma_lock_ptr, sl_flags);
                return false;
            }
        }
    }

    // Apply the unmap logic to the VMA list. Removed nodes retain their
    // backing references until after invalidation and frame release.
    VMA *retired = nullptr;
    if (!vma_unmap(&p->vmalist->head, addr, end_addr, &retired)) {
        spinlock_release_irqrestore(p->vma_lock_ptr, sl_flags);
        return false;
    }

    // Clear the PTEs under the SAME lock: fork's clone (which holds it) does
    // a check-free pmm_refcount_inc per present leaf; a PTE cleared between
    // its read and its bump panics "refcount_inc on free frame" or worse,
    // silently maps a reallocated frame into the child. The flush stays
    // after the unlock - never shoot down under a lock another core may be
    // spinning on with interrupts disabled.
    const size_t num_pages = length / 4096;
    uint64_t *freed_phys = nullptr;
#ifdef DEBUG
    if (!g_munmap_debug_oom)
#endif
        freed_phys = static_cast<uint64_t *>(malloc(num_pages * sizeof(uint64_t)));

    if (!freed_phys) {
        // Heap exhausted (or the ktest hook forced it): zero-allocation
        // fallback. The range is torn down in fixed stack-buffer chunks,
        // each chunk with the fast path's ordering - clear under the lock
        // with no flush, release, ONE batched invalidate, futex notify,
        // then free - so no shootdown and no frame release ever happens
        // under the vma lock. Re-acquiring the lock per chunk opens a
        // window where a fresh mmap re-uses the just-holed range; the
        // per-page VMA check spares such a mapping, because walking it
        // would steal the fresh mapping's PTEs and frames - the exact
        // hazard one continuous hold prevents on the fast path.
        constexpr size_t k_oom_chunk_pages = 32;
        uint64_t chunk_frames[k_oom_chunk_pages];
        spinlock_release_irqrestore(p->vma_lock_ptr, sl_flags);
        for (uint64_t chunk = addr; chunk < end_addr;) {
            const uint64_t pages_left = (end_addr - chunk) / 4096;
            const uint64_t chunk_pages =
                pages_left < k_oom_chunk_pages ? pages_left : static_cast<uint64_t>(k_oom_chunk_pages);
            const uint64_t chunk_end = chunk + chunk_pages * 4096;
            size_t freed_count = 0;
            size_t cleared_count = 0;
            uint64_t chunk_flags = spinlock_acquire_irqsave(p->vma_lock_ptr);
            for (uint64_t virt = chunk; virt < chunk_end; virt += 4096) {
                if (vma_find(p->vmalist->head, virt))
                    continue;
                uint64_t phys = vmm_virt_to_phys_in(p->page_table, virt);
                if (!phys)
                    continue;
                const bool external = (vmm_get_page_flags_in(p->page_table, virt) & PTE_EXTERNAL) != 0;
                vmm_unmap_page_no_flush(p->page_table, virt);
                cleared_count++;
                if (!external)
                    chunk_frames[freed_count++] = phys;
            }
            spinlock_release_irqrestore(p->vma_lock_ptr, chunk_flags);
            if (cleared_count > 0)
                vmm_invalidate_tlb_range(chunk, chunk_pages);
            if (freed_count > 0) {
#ifdef DEBUG
                g_mmap_debug_rollback_seq = 2;
#endif
                futex_notify_freed_frames(chunk_frames, freed_count);
#ifdef DEBUG
                g_mmap_debug_notify_frames += freed_count;
                g_mmap_debug_rollback_seq = 3;
#endif
                for (size_t i = 0; i < freed_count; i++)
                    pmm_free_frame(reinterpret_cast<void *>(chunk_frames[i]));
#ifdef DEBUG
                g_mmap_debug_rollback_seq = 4;
#endif
            }
            chunk = chunk_end;
        }
        vma_free_all(retired);
        return true;
    }

    size_t freed_count = 0;
    size_t cleared_count = 0;
    for (uint64_t virt = addr; virt < end_addr; virt += 4096) {
        uint64_t phys = vmm_virt_to_phys_in(p->page_table, virt);
        if (!phys)
            continue;
        const bool external = (vmm_get_page_flags_in(p->page_table, virt) & PTE_EXTERNAL) != 0;
        vmm_unmap_page_no_flush(p->page_table, virt);
        cleared_count++;
        if (!external)
            freed_phys[freed_count++] = phys;
    }
    spinlock_release_irqrestore(p->vma_lock_ptr, sl_flags);

    if (cleared_count > 0)
        vmm_invalidate_tlb_range(addr, num_pages);

    // Wake futex waiters keyed on the freed pages BEFORE the frames return
    // to the PMM: once recycled, a new owner's futex would inherit (and
    // cross-wake) the stale waiters otherwise.
    futex_notify_freed_frames(freed_phys, freed_count);
#ifdef DEBUG
    g_mmap_debug_notify_frames += freed_count;
#endif
    for (size_t i = 0; i < freed_count; i++)
        pmm_free_frame(reinterpret_cast<void *>(freed_phys[i]));
    free(freed_phys);
    vma_free_all(retired);

    return true;
}

static bool shm_release_owner_reference(Process *p, int id)
{
    if (id < 0 || id >= 64)
        return false;

    uint64_t sl_flags = spinlock_acquire_irqsave(&g_shm_lock);
    ShmBlock *block = &g_shm_blocks[id];
    if (!block->used) {
        spinlock_release_irqrestore(&g_shm_lock, sl_flags);
        return false;
    }

    const uint64_t caller_pid = p ? p->pid : 0;
    const uint32_t caller_uid = p ? p->uid : 0;
    if (caller_uid != 0 && block->owner_pid != caller_pid) {
        spinlock_release_irqrestore(&g_shm_lock, sl_flags);
        return false;
    }

    const uint64_t phys_start = block->phys_addr;
    const size_t size = block->size;
    block->used = false;
    block->phys_addr = 0;
    block->size = 0;
    block->owner_pid = 0;
    spinlock_release_irqrestore(&g_shm_lock, sl_flags);

    for (uint64_t i = 0; i < size; i += 4096) {
        pmm_refcount_dec(reinterpret_cast<void *>(phys_start + i));
    }
    return true;
}

void shm_cleanup_process(Process *proc)
{
    if (!proc)
        return;

    for (int id = 0; id < 64; id++) {
        shm_unmap_from_process(proc, id);
    }

    for (int id = 0; id < 64; id++) {
        uint64_t sl_flags = spinlock_acquire_irqsave(&g_shm_lock);
        bool owned = g_shm_blocks[id].used && g_shm_blocks[id].owner_pid == proc->pid;
        spinlock_release_irqrestore(&g_shm_lock, sl_flags);
        if (owned) {
            shm_release_owner_reference(proc, id);
        }
    }
}

[[nodiscard]] static uint64_t sys_open(const char *filename, int flags, uint64_t mode)
{
    char k_path[512];
    if (!copy_string_from_user(filename, k_path, sizeof(k_path) - 1))
        return static_cast<uint64_t>(-EFAULT);
    return static_cast<uint64_t>(vfs_open(k_path, flags, static_cast<mode_t>(mode)));
}

constexpr uint64_t IO_CHUNK = 64 * 1024;

[[nodiscard]] static uint64_t sys_close(int fd)
{
    return static_cast<uint64_t>(fd_close(fd));
}

[[nodiscard]] static int64_t sys_dup2(int oldfd, int newfd)
{
    if (oldfd < 0 || oldfd >= MAX_OPEN_FILES || newfd < 0 || newfd >= MAX_OPEN_FILES)
        return -EBADF;

    File *file = fd_get(oldfd);
    if (!file)
        return -EBADF;
    if (oldfd == newfd) {
        file_release(file);
        return newfd; // a no-op that still validates both descriptors
    }

    Process *p = process_get_current();
    if (!p || !p->fdtab) {
        file_release(file);
        return -EBADF;
    }

    // Swap the descriptor under the table lock; the file it referred to is
    // released afterwards (a close can do real work).
    File *replaced = nullptr;
    uint64_t flags = spinlock_acquire_irqsave(&p->fdtab->lock);
    replaced = p->fdtab->fds[newfd].file;
    p->fdtab->fds[newfd].file = file;
    p->fdtab->fds[newfd].flags = 0; // dup2 clears FD_CLOEXEC on the new descriptor
    file_ref(file);
    spinlock_release_irqrestore(&p->fdtab->lock, flags);

    if (replaced)
        file_release(replaced);
    file_release(file);
    return newfd;
}

extern void process_exit(int32_t status);
extern void scheduler_yield();
extern Process *process_get_current();
extern uint64_t *vmm_create_address_space();

static void user_task_wrapper()
{
    Process *p = process_get_current();
    KLOG(LogModule::Kernel, LogLevel::Info, "launching process: pid=%lu entry=0x%lx cr3=%p", p->pid, p->exec_entry,
         reinterpret_cast<void *>(p->page_table));

    if (p->exec_entry != 0) {
        KLOG(LogModule::Kernel, LogLevel::Info, "entering user mode: rip=0x%lx rsp=0x%lx", p->exec_entry, p->exec_sp);
        enter_user_mode(p->exec_entry, p->exec_sp);
    }

    KLOG(LogModule::Kernel, LogLevel::Error, "process %lu fell through to exit(-1)", p->pid);
    process_exit(-1);
}

// Terminate the caller's thread group for exec, mirroring exit-group:
// SIGKILL every live member through the locked signal path, wait for the
// deaths, then reap the joinable zombies so the deferred-free paths own
// their stacks and structs. Every kernel wait loop breaks on a pending
// fatal signal, so parked members reach their deaths on their own.
// Returns false only when a member wedged past the deadline: the caller
// must then NOT touch the address space (a live sibling would keep
// running on freed page tables); the stragglers still die at their next
// signal delivery.
static bool exec_terminate_thread_group(Process *leader)
{
    // Gate the window BEFORE the first kill scan: a thread published to the
    // list after the scan survives unsignaled, then runs on the old address
    // space after the swap (wild faults into freed frames) or wedges the
    // death deadline into a spurious exec refusal. sys_thread_create
    // refuses members of a gated group with -11; the swap critical section
    // in do_exec (or the refusal return below) drops the gate.
    {
        const uint64_t gate_flags = scheduler_big_lock_irqsave();
        leader->exec_in_progress = true;
        scheduler_big_unlock_irqrestore(gate_flags);
    }

    process_group_kill_siblings(leader);

    // 1 s wall-clock bound; yielding lets the members run to their deaths
    // (on UP it is the only thing that does).
    constexpr uint64_t k_member_death_deadline_ms = 1000;
    const uint32_t freq = timer_get_frequency();
    const uint64_t deadline = timer_get_ticks() + (freq != 0 ? (k_member_death_deadline_ms * freq + 999) / 1000
                                                             : k_member_death_deadline_ms * 1000);

    while (true) {
        uint64_t zombie_tids[16];
        size_t zombie_count = 0;
        bool live_member = false;

        const uint64_t flags = scheduler_big_lock_irqsave();
        Process *scan = scheduler_get_process_list();
        if (scan) {
            do {
                if (scan != leader && scan->leader_pid == leader->leader_pid) {
                    if (scan->state == ProcessState_Zombie) {
                        if (zombie_count < sizeof(zombie_tids) / sizeof(zombie_tids[0]))
                            zombie_tids[zombie_count++] = scan->pid;
                    } else {
                        live_member = true;
                    }
                }
                scan = scan->next;
            } while (scan != scheduler_get_process_list());
        }
        scheduler_big_unlock_irqrestore(flags);

        if (!live_member && zombie_count == 0)
            return true; // the group is the caller alone

        // Reap the dead members now: the exec'ed image never learns their
        // tids, so nobody else would collect them. Detached members are
        // parented to pid 0 — not the caller's children — and belong to
        // the kernel-zombie reaper, whose passes run on every schedule.
        for (size_t i = 0; i < zombie_count; i++) {
            int32_t status = 0;
            (void)process_waitpid(static_cast<int64_t>(zombie_tids[i]), &status, WNOHANG);
        }

        if (timer_get_ticks() >= deadline)
            return false;

        scheduler_yield();
    }
}

// A user vector of string pointers (argv or envp) copied into kernel
// memory: the pointer array, null-terminated, and one packed block of bytes.
struct ExecStrings
{
    char **vec = nullptr;
    char *bytes = nullptr;
    size_t count = 0;
    size_t byte_capacity = 0;

    ~ExecStrings()
    {
        free((void *)vec);
        free(bytes);
    }
};

// Limits on one exec vector.
constexpr size_t EXEC_MAX_STRINGS = 4096;
constexpr size_t EXEC_MAX_BYTES = 128u * 1024u;

[[nodiscard]] static int64_t exec_prepend_script(ExecStrings *base, const char *interpreter, const char *argument,
                                                 const char *script)
{
    const size_t inserted = argument && argument[0] ? size_t{3} : size_t{2};
    if (base->count > EXEC_MAX_STRINGS - inserted)
        return -E2BIG;

    size_t bytes = kstring::strlen(interpreter) + 1 + kstring::strlen(script) + 1;
    if (inserted == 3)
        bytes += kstring::strlen(argument) + 1;
    for (size_t i = 1; i < base->count; i++)
        bytes += kstring::strlen(base->vec[i]) + 1;
    if (bytes > EXEC_MAX_BYTES)
        return -E2BIG;

    char **vec = static_cast<char **>(malloc((base->count + inserted + 1) * sizeof(char *)));
    char *storage = static_cast<char *>(malloc(bytes ? bytes : 1));
    if (!vec || !storage) {
        free((void *)vec);
        free(storage);
        return -ENOMEM;
    }

    size_t cursor = 0;
    auto append = [&](const char *text, size_t index) {
        const size_t length = kstring::strlen(text);
        kstring::memcpy(storage + cursor, text, length + 1);
        vec[index] = storage + cursor;
        cursor += length + 1;
    };
    size_t index = 0;
    append(interpreter, index++);
    if (inserted == 3)
        append(argument, index++);
    append(script, index++);
    for (size_t i = 1; i < base->count; i++)
        append(base->vec[i], index++);
    vec[index] = nullptr;

    free((void *)base->vec);
    free(base->bytes);
    base->vec = vec;
    base->bytes = storage;
    base->count = base->count ? base->count - 1 + inserted : inserted;
    base->byte_capacity = bytes;
    return 0;
}

// Returns 0, or -errno: EFAULT for a pointer that is not readable user
// memory, E2BIG past either limit.
[[nodiscard]] static int64_t copy_exec_strings(const char *const *user_vec, ExecStrings *out)
{
    if (!user_vec)
        return 0; // no vector is an empty one

    // Pass 1 sizes the copy, so nothing is allocated for an invalid or
    // oversized vector. The pointers are read again in pass 2: user memory
    // may change in between, and every length is re-checked there.
    size_t count = 0;
    size_t bytes = 0;
    for (;;) {
        const char *str = nullptr;
        STAC();
        const bool ok = safe_copy_from_user((void *)&str, (const void *)(user_vec + count), sizeof(str));
        CLAC();
        if (!ok)
            return -EFAULT;
        if (!str)
            break;
        if (count == EXEC_MAX_STRINGS)
            return -E2BIG;
        const size_t len = validate_user_string(str, EXEC_MAX_BYTES + 1);
        if (len == static_cast<size_t>(-1))
            return validate_user_ptr(str, 1, false) ? -E2BIG : -EFAULT;
        bytes += len + 1;
        if (bytes > EXEC_MAX_BYTES)
            return -E2BIG;
        count++;
    }

    out->vec = static_cast<char **>(malloc((count + 1) * sizeof(char *)));
    out->bytes = static_cast<char *>(malloc(bytes ? bytes : 1));
    out->byte_capacity = bytes;
    if (!out->vec || !out->bytes)
        return -ENOMEM;

    char *cursor = out->bytes;
    for (size_t i = 0; i < count; i++) {
        const char *str = nullptr;
        STAC();
        const bool ok = safe_copy_from_user((void *)&str, (const void *)(user_vec + i), sizeof(str));
        CLAC();
        if (!str || !ok)
            return -EFAULT;
        const size_t len = validate_user_string(str, EXEC_MAX_BYTES + 1);
        if (len == static_cast<size_t>(-1))
            return -EFAULT; // replaced by a bad or oversized string since pass 1
        const size_t used = static_cast<size_t>(cursor - out->bytes);
        if (used > out->byte_capacity || len + 1 > out->byte_capacity - used)
            return -E2BIG; // replaced by a longer string since pass 1
        STAC();
        const bool copied = safe_copy_from_user(cursor, str, len + 1);
        CLAC();
        if (!copied)
            return -EFAULT;
        out->vec[i] = cursor;
        cursor += len + 1;
    }
    out->vec[count] = nullptr;
    out->count = count;
    return 0;
}

// Releases a loader that never took over an address space (every failure
// before the exec's point of no return).
static void exec_free_loader(Process *loader_proc)
{
    vmm_free_address_space(loader_proc->page_table);
    if (loader_proc->vmalist) {
        if (loader_proc->vmalist->head)
            vma_free_all(loader_proc->vmalist->head);
        vma_list_free(loader_proc->vmalist);
    }
    aligned_free(loader_proc);
}

struct ExecImage
{
    kstd::unique_ptr<uint8_t[]> headers;
    kstd::unique_ptr<uint8_t[]> eager;
    VNode *node = nullptr;
    uint64_t file_size = 0;
    bool registered = false;
    bool demand = false;

    ExecImage() = default;
    ExecImage(const ExecImage &) = delete;
    ExecImage &operator=(const ExecImage &) = delete;
    ~ExecImage()
    {
        if (!node)
            return;
        if (registered)
            vfs_mapping_close(node);
        else
            vfs_close_vnode(node);
    }
};

struct ShebangInfo
{
    bool active = false;
    char interpreter[512] = {};
    char argument[256] = {};
};

// Read only the bounded first line. The final interpreter is opened through
// the normal ELF path below, so scripts and binaries share permission checks.
[[nodiscard]] static int64_t exec_read_shebang(const char *resolved, ShebangInfo *out)
{
    int lookup_err = 0;
    VNode *node = vfs_lookup_vnode_ex(resolved, &lookup_err);
    if (!node)
        return -lookup_err;
    if (node->is_dir || !vfs_check_permission(node, 1) || !node->ops || !node->ops->read) {
        vfs_close_vnode(node);
        return -EACCES;
    }
    if (node->size < 2) {
        vfs_close_vnode(node);
        return 0;
    }

    uint8_t line[256];
    const size_t bytes = node->size < sizeof(line) ? static_cast<size_t>(node->size) : sizeof(line);
    if (!elf_read_file(node, line, bytes, 0)) {
        vfs_close_vnode(node);
        return -EIO;
    }
    if (line[0] != '#' || line[1] != '!') {
        vfs_close_vnode(node);
        return 0;
    }

    size_t end = 0;
    while (end < bytes && line[end] != '\n') {
        if (line[end] == 0) {
            vfs_close_vnode(node);
            return -ENOEXEC;
        }
        end++;
    }
    if (end == sizeof(line)) {
        vfs_close_vnode(node);
        return -ENOEXEC;
    }
    while (end > 0 && (line[end - 1] == '\r' || line[end - 1] == ' ' || line[end - 1] == '\t'))
        end--;

    size_t start = 2;
    while (start < end && (line[start] == ' ' || line[start] == '\t'))
        start++;
    size_t name_end = start;
    while (name_end < end && line[name_end] != ' ' && line[name_end] != '\t')
        name_end++;
    if (name_end == start || line[start] != '/' || name_end - start >= sizeof(out->interpreter)) {
        vfs_close_vnode(node);
        return -ENOEXEC;
    }

    kstring::memcpy(out->interpreter, line + start, name_end - start);
    out->interpreter[name_end - start] = '\0';
    size_t argument_start = name_end;
    while (argument_start < end && (line[argument_start] == ' ' || line[argument_start] == '\t'))
        argument_start++;
    if (end - argument_start >= sizeof(out->argument)) {
        vfs_close_vnode(node);
        return -ENOEXEC;
    }
    if (argument_start < end) {
        kstring::memcpy(out->argument, line + argument_start, end - argument_start);
        out->argument[end - argument_start] = '\0';
    }
    out->active = true;
    vfs_close_vnode(node);
    return 0;
}

// Open an executable and read its header prefix. Cache-backed, congruent
// images need no whole-file buffer; every other image retains the eager path.
[[nodiscard]] static int64_t exec_open_image(const char *resolved, ExecImage *image)
{
    int lookup_err = 0;
    VNode *node = vfs_lookup_vnode_ex(resolved, &lookup_err);
    if (!node)
        return -lookup_err;

    const bool runnable = !node->is_dir && vfs_check_permission(node, 1) && node->ops && node->ops->read;
    if (!runnable) {
        vfs_close_vnode(node);
        return -EACCES;
    }

    image->node = node;
    if (vfs_mmap_supported(node)) {
        VNode *canonical = vfs_mapping_add(node);
        if (!canonical)
            return -ENOMEM;
        image->registered = true;
        image->node = canonical;
        vfs_close_vnode(node);
    }
    image->file_size = image->node->size;
    if (image->file_size < sizeof(Elf64_Ehdr))
        return -ENOEXEC;

    Elf64_Ehdr ehdr = {};
    if (!elf_read_file(image->node, &ehdr, sizeof(ehdr), 0))
        return -EIO;
    uint64_t phdr_bytes = 0;
    uint64_t phdr_end = 0;
    if (__builtin_mul_overflow(ehdr.e_phnum, sizeof(Elf64_Phdr), &phdr_bytes) ||
        __builtin_add_overflow(ehdr.e_phoff, phdr_bytes, &phdr_end) || phdr_end > image->file_size)
        return -ENOEXEC;

    kstd::unique_ptr<uint8_t[]> headers(static_cast<uint8_t *>(malloc(phdr_end ? phdr_end : 1)));
    if (!headers)
        return -ENOMEM;
    if (!elf_read_file(image->node, headers.get(), phdr_end, 0))
        return -EIO;
    if (!elf_validate(headers.get(), image->file_size))
        return -ENOEXEC;
    image->headers.reset(headers.release());
    image->demand = image->registered && elf_file_layout_supported(image->headers.get(), image->file_size);
    if (image->demand)
        return 0;

    kstd::unique_ptr<uint8_t[]> eager(static_cast<uint8_t *>(malloc(image->file_size ? image->file_size : 1)));
    if (!eager)
        return -ENOMEM;
    if (!elf_read_file(image->node, eager.get(), image->file_size, 0))
        return -EIO;
    if (!elf_validate(eager.get(), image->file_size))
        return -ENOEXEC;
    image->eager.reset(eager.release());
    return 0;
}

// Replaces the caller's image with the program at `path`. argv and envp
// are user arrays of user string pointers; either may be null. Everything
// that can fail does so before the point of no return with the caller
// untouched; after it the function only sets up the return to user mode.
[[nodiscard]] static int64_t do_execve(const char *path, const char *const *user_argv, const char *const *user_envp,
                                       SyscallFrame *frame)
{
    Process *p = process_get_current();
    if (!p)
        return -EPERM;

    char k_path[512];
    if (!copy_string_from_user(path, k_path, sizeof(k_path) - 1))
        return -EFAULT;

    ExecStrings argv, envp;
    int64_t err = copy_exec_strings(user_argv, &argv);
    if (err < 0)
        return err;
    err = copy_exec_strings(user_envp, &envp);
    if (err < 0)
        return err;

    // Resolve against the working directory under its lock: another thread
    // of the group may be rewriting it.
    char cwd[256];
    {
        const uint64_t cwd_flags = spinlock_acquire_irqsave(&p->cwd_lock);
        kstring::memcpy(cwd, p->cwd, sizeof(cwd));
        cwd[sizeof(cwd) - 1] = '\0';
        spinlock_release_irqrestore(&p->cwd_lock, cwd_flags);
    }
    char resolved[512];
    vfs_resolve_relative_path(cwd, k_path, resolved);

    // A script contributes its interpreter, optional argument, and pathname
    // before the original argv[1..]. Resolve iteratively so nested scripts
    // use the same bounded parser and permission checks. Four transitions are
    // allowed; a repeated interpreter or a fifth returns ELOOP.
    char interpreters[4][512];
    size_t interpreter_count = 0;
    for (size_t depth = 0; depth < 4; depth++) {
        ShebangInfo script;
        err = exec_read_shebang(resolved, &script);
        if (err < 0)
            return err;
        if (!script.active)
            break;
        for (size_t i = 0; i < interpreter_count; i++) {
            if (kstring::strcmp(interpreters[i], script.interpreter) == 0)
                return -ELOOP;
        }
        if (kstring::strcmp(resolved, script.interpreter) == 0)
            return -ELOOP;

        kstring::strncpy(interpreters[interpreter_count++], script.interpreter, 511);
        err = exec_prepend_script(&argv, script.interpreter, script.argument[0] ? script.argument : nullptr, resolved);
        if (err < 0)
            return err;
        kstring::strncpy(resolved, script.interpreter, 511);
        resolved[511] = '\0';
    }
    if (interpreter_count == 4) {
        ShebangInfo fifth;
        err = exec_read_shebang(resolved, &fifth);
        if (err < 0)
            return err;
        if (fifth.active)
            return -ELOOP;
    }

    ExecImage image;
    err = exec_open_image(resolved, &image);
    if (err < 0)
        return err;

    uint64_t *new_pml4 = vmm_create_address_space();
    if (!new_pml4)
        return -ENOMEM;

    auto *loader_proc = static_cast<Process *>(aligned_alloc(64, sizeof(Process)));
    if (!loader_proc) {
        vmm_free_address_space(new_pml4);
        return -ENOMEM;
    }
    kstring::zero_memory(loader_proc, sizeof(Process));

    kstring::memcpy(loader_proc, p, sizeof(Process));
    loader_proc->page_table = new_pml4;
    // The loader MUST NOT alias the live process's VmaList object: resetting
    // its head would destroy the running list here, and the handoff below
    // would then free the freshly loaded list instead of the old one. Give
    // the loader its own object, exactly like kernel_exec.
    loader_proc->vmalist = vma_list_alloc();
    if (!loader_proc->vmalist) {
        exec_free_loader(loader_proc);
        return -ENOMEM;
    }

    // The image validated, so a load failure is an allocation failure.
    ElfImageInfo info = {};
    const uint64_t entry =
        image.demand ? elf_load_user_file(image.headers.get(), image.file_size, image.node, loader_proc, &info)
                     : elf_load_user(image.eager.get(), image.file_size, loader_proc, &info);
    if (entry == 0) {
        exec_free_loader(loader_proc);
        return -ENOMEM;
    }

    // Install the new image's TLS (block + TCB) in the loader's fresh space
    // BEFORE the point of no return: an allocation failure here unwinds
    // exactly like a loader failure, with nothing swapped. The loader is a
    // byte copy of p, so its pid is the exec'ing leader's (exec preserves
    // the pid) and tls_install writes the correct TCB tid. Give the loader
    // its own vma lock — a memcpy of a lock word held elsewhere would
    // deadlock — instead of the borrowed live one.
    spinlock_init(&loader_proc->vma_lock);
    loader_proc->vma_lock_ptr = &loader_proc->vma_lock;
    const bool tls_installed = image.demand
                                   ? elf_install_tls_file(loader_proc, image.headers.get(), image.file_size, image.node)
                                   : elf_install_tls(loader_proc, image.eager.get(), image.file_size);
    if (!tls_installed) {
        exec_free_loader(loader_proc);
        KLOG(LogModule::Kernel, LogLevel::Warn, "exec: pid %lu tls install failed", p->pid);
        return -ENOMEM;
    }

    // The initial stack carries argv, envp and the auxiliary vector. A
    // program started without arguments is named by its path.
    const char *default_argv[2] = {resolved, nullptr};
    const char *const *name_vec = argv.vec ? argv.vec : default_argv;
    const uint64_t sp = elf_setup_stack(loader_proc, info, name_vec, envp.vec, resolved);
    if (sp == 0) {
        exec_free_loader(loader_proc);
        return -ENOMEM;
    }
    ProcessExecInfo *new_exec_info = process_exec_info_alloc(name_vec, envp.vec);
    if (!new_exec_info) {
        exec_free_loader(loader_proc);
        return -ENOMEM;
    }
    // Point of no return for the thread group: POSIX exec terminates all
    // other threads. The members must die BEFORE the swap — a live
    // sibling would keep running on the freed old page tables (wild
    // faults / cross-process writes into reused frames) and would hold
    // shared VMA/fd references the reaper cannot account for.
    if (!exec_terminate_thread_group(p)) {
        exec_free_loader(loader_proc);
        process_exec_info_unref(new_exec_info);
        // The group lives on (the exec was refused): drop the create gate
        // so the surviving members can spawn threads again.
        {
            const uint64_t gate_flags = scheduler_big_lock_irqsave();
            p->exec_in_progress = false;
            scheduler_big_unlock_irqrestore(gate_flags);
        }
        KLOG(LogModule::Kernel, LogLevel::Warn, "exec: pid %lu members never died; refusing to swap address space",
             p->pid);
        return -EAGAIN;
    }

    uint64_t *old_pml4 = p->page_table;
    VMA *old_vma_list = p->vmalist->head;
    ProcessExecInfo *old_exec_info = p->exec_info;

    {
        // Swap under the scheduler big lock (outermost) with the VMA leaf
        // nested: the reaper's share classification, thread creation and
        // the sever walk below all run under the big lock alone, so the
        // swap and the severing of the dead members' stale references
        // must be ONE critical section — a reaper running between the two
        // would classify a just-unlinked member against the old pointers
        // and free the address space a second time.
        const uint64_t sched_flags = scheduler_big_lock_irqsave();
        const uint64_t vma_flags = spinlock_acquire_irqsave(p->vma_lock_ptr);
        p->page_table = new_pml4;
        p->vmalist->head = loader_proc->vmalist->head;
        p->exec_info = new_exec_info;
        p->exec_entry = info.entry;
        // The task is named after the program, as a shell would spell it.
        const char *slash = kstring::strrchr(resolved, '/');
        kstring::strncpy(p->name, slash ? slash + 1 : resolved, 31);
        // The new TLS state rides the same swap: fs_base plus the
        // group-wide template facts later thread creations clone from.
        p->fs_base = loader_proc->fs_base;
        p->tls_template_va = loader_proc->tls_template_va;
        p->tls_template_size = loader_proc->tls_template_size;
        p->tls_template_filesz = loader_proc->tls_template_filesz;
        p->tls_align = loader_proc->tls_align;
        spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags);

        // The exec'ing member is now a group of one, exactly like a
        // forked leader: its own VMA lock (a thread until now borrowed the
        // group leader's, and that leader is dead), its own group id, and
        // no recorded user stack — the old mapping went with the old
        // address space.
        p->vma_lock_ptr = &p->vma_lock;
        p->leader_pid = p->pid;
        p->user_stack_lo = 0;
        p->user_stack_size = 0;
        // The thread-owned TLS mapping went with the old address space the
        // same way: the fresh TCB at fs_base is all this thread has now.
        p->tls_lo = 0;
        p->tls_len = 0;
        // The teardown window is over: the old members are dead and the new
        // image is a group of one, so thread creation is legal again.
        p->exec_in_progress = false;
        p->execed = true; // the parent may no longer move this process between groups
        // Drop any signal the old group's death cascade left pending on the
        // survivor: each killed member's process_exit group-signals its
        // surviving members, so the exec'ing thread carries a SIGKILL aimed
        // at the OLD image — delivered at the syscall trampoline it would
        // kill the fresh image before its first instruction. Clearing under
        // the same big-lock hold as the swap means no sender can land in
        // between; anything sent after the swap targets the new image and
        // is delivered to it legitimately.
        // POSIX exec: a caught signal returns to its default action in the
        // new image, an ignored one stays ignored.
        signal_reset_for_exec(p);

        scheduler_sever_dead_group_references(old_pml4);
        scheduler_big_unlock_irqrestore(sched_flags);
    }

    process_exec_info_unref(old_exec_info);

    // Descriptors survive exec unless they were marked close-on-exec.
    fd_close_cloexec(p);

    loader_proc->vmalist->head = nullptr;
    vma_list_free(loader_proc->vmalist);
    loader_proc->vmalist = nullptr;
    aligned_free(loader_proc);

    if (frame) {
        // The new image starts with every register the frame holds clear.
        frame->rip = info.entry;
        frame->rsp = sp;
        frame->rbx = frame->rbp = frame->r12 = frame->r13 = frame->r14 = frame->r15 = 0;
        frame->arg4 = frame->arg5 = frame->arg6 = 0;
    }

    uint64_t new_pml4_phys = reinterpret_cast<uint64_t>(new_pml4) - vmm_get_hhdm_offset();
    vmm_switch_address_space(reinterpret_cast<uint64_t *>(new_pml4_phys));

    // The exec'ing thread returns to user through the syscall return path,
    // not through the context-switch choke point, so the new thread pointer
    // must be loaded here or fs still names the dead image's TCB.
    cpu_set_user_fs_base(p->fs_base);

    if (old_pml4)
        vmm_free_address_space(old_pml4);
    if (old_vma_list)
        vma_free_all(old_vma_list);

    return 0;
}

// Launches `path` as a new process of the calling (kernel) task: the boot
// path's way of starting init and the debug self-tests. argv and envp are
// kernel arrays; a null argv names the program by its path. Returns the
// child's pid, or -errno.
[[nodiscard]] int64_t kernel_exec(const char *path, const char *const argv[], const char *const envp[])
{
    Process *p = process_get_current();
    if (!p) {
        KLOG(LogModule::Kernel, LogLevel::Error, "kernel_exec: no current process for %s", path ? path : "(null)");
        return -EPERM;
    }

    char resolved[512];
    vfs_resolve_relative_path(p->cwd, path, resolved);

    ExecImage image;
    int64_t err = exec_open_image(resolved, &image);
    if (err < 0) {
        KLOG(LogModule::Kernel, LogLevel::Error, "kernel_exec: cannot load %s (%ld)", resolved,
             static_cast<long>(-err));
        return err;
    }

    auto *loader_proc = static_cast<Process *>(aligned_alloc(64, sizeof(Process)));
    if (!loader_proc) {
        KLOG(LogModule::Kernel, LogLevel::Error, "kernel_exec: loader process allocation failed for %s", resolved);
        return -ENOMEM;
    }
    kstring::zero_memory(loader_proc, sizeof(Process));
    loader_proc->page_table = vmm_create_address_space();
    loader_proc->vmalist = vma_list_alloc();
    if (!loader_proc->page_table || !loader_proc->vmalist) {
        exec_free_loader(loader_proc);
        KLOG(LogModule::Kernel, LogLevel::Error, "kernel_exec: address space allocation failed for %s", resolved);
        return -ENOMEM;
    }
    loader_proc->uid = p->uid;
    loader_proc->gid = p->gid;
    loader_proc->parent_pid = p->pid;
    spinlock_init(&loader_proc->vma_lock);
    loader_proc->vma_lock_ptr = &loader_proc->vma_lock;

    ElfImageInfo info = {};
    const uint64_t entry =
        image.demand ? elf_load_user_file(image.headers.get(), image.file_size, image.node, loader_proc, &info)
                     : elf_load_user(image.eager.get(), image.file_size, loader_proc, &info);
    if (entry == 0) {
        exec_free_loader(loader_proc);
        KLOG(LogModule::Kernel, LogLevel::Error, "kernel_exec: elf_load_user failed for %s", resolved);
        return -ENOMEM;
    }

    // Install the image's TLS before the task exists: a failure here
    // unwinds exactly like a loader failure, with no half-built child to
    // tear down. The loader is a throwaway with pid 0, so the TCB's tid is
    // patched to the child's pid below, before the child can ever run.
    const bool tls_installed = image.demand
                                   ? elf_install_tls_file(loader_proc, image.headers.get(), image.file_size, image.node)
                                   : elf_install_tls(loader_proc, image.eager.get(), image.file_size);
    if (!tls_installed) {
        exec_free_loader(loader_proc);
        KLOG(LogModule::Kernel, LogLevel::Error, "kernel_exec: tls install failed for %s", resolved);
        return -ENOMEM;
    }

    const char *default_argv[2] = {path, nullptr};
    const char *const *name_vec = argv ? argv : default_argv;
    const uint64_t sp = elf_setup_stack(loader_proc, info, name_vec, envp, resolved);
    if (sp == 0) {
        exec_free_loader(loader_proc);
        KLOG(LogModule::Kernel, LogLevel::Error, "kernel_exec: initial stack allocation failed for %s", resolved);
        return -ENOMEM;
    }
    ProcessExecInfo *exec_info = process_exec_info_alloc(name_vec, envp);
    if (!exec_info) {
        exec_free_loader(loader_proc);
        return -ENOMEM;
    }

    // Deferred creation: fill address-space fields BEFORE the task becomes
    // visible to other cores. Queueing first raced the field stores, and a
    // fast core could enter user mode with the kernel page tables still
    // active (observed as a supervisor-only 2MiB fault at the ELF entry).
    Process *child = scheduler_create_task_deferred(user_task_wrapper, path);
    if (!child) {
        process_exec_info_unref(exec_info);
        exec_free_loader(loader_proc);
        KLOG(LogModule::Kernel, LogLevel::Error, "kernel_exec: scheduler_create_task failed for %s", resolved);
        return -ENOMEM;
    }

    child->exec_info = exec_info;
    child->page_table = loader_proc->page_table;
    child->vmalist->head = loader_proc->vmalist->head;
    child->exec_entry = info.entry;
    child->exec_sp = sp;
    child->execed = true;

    // The TLS state rides the handoff with the address space. The TCB was
    // written with the throwaway loader's pid; fix tid in place through
    // the direct map — vmm_virt_to_phys_in folds the page offset into its
    // return, so the translated address lands on the TCB's first byte.
    child->fs_base = loader_proc->fs_base;
    child->tls_template_va = loader_proc->tls_template_va;
    child->tls_template_size = loader_proc->tls_template_size;
    child->tls_template_filesz = loader_proc->tls_template_filesz;
    child->tls_align = loader_proc->tls_align;
    if (child->fs_base != 0) {
        const uint64_t tcb_phys = vmm_virt_to_phys_in(child->page_table, child->fs_base);
        if (tcb_phys != 0)
            reinterpret_cast<UniTcb *>(vmm_phys_to_virt(tcb_phys))->tid = child->pid;
    }

    // Capture before publishing: the task can run and exit on another core
    // the moment it is queued.
    const int64_t child_pid = static_cast<int64_t>(child->pid);

    loader_proc->vmalist->head = nullptr;
    vma_list_free(loader_proc->vmalist);
    aligned_free(loader_proc);

    scheduler_enqueue_task(child);
    KLOG(LogModule::Kernel, LogLevel::Info, "kernel_exec: launched %s as pid %lu", resolved,
         static_cast<uint64_t>(child_pid));
    return child_pid;
}

static uint64_t sys_getprocs(ProcessInfo *out, uint64_t max_count)
{
    if (max_count == 0)
        return 0;
    if (max_count > (uint64_t)SIZE_MAX / sizeof(ProcessInfo))
        return static_cast<uint64_t>(-1);
    const size_t out_bytes = sizeof(ProcessInfo) * (size_t)max_count;
    if (!validate_user_ptr(out, out_bytes, true))
        return static_cast<uint64_t>(-1);

    // Snapshot under the scheduler lock: an unlocked walk raced process
    // teardown (unlink + free) and followed dangling next pointers into the
    // user-visible output. The heap alloc happens before locking (heap lock
    // must not nest inside the scheduler lock).
    ProcessInfo *snap = static_cast<ProcessInfo *>(malloc(out_bytes));
    if (!snap)
        return static_cast<uint64_t>(-1);
    kstring::zero_memory(snap, out_bytes);

    uint64_t count = 0;
    const uint64_t sched_flags = scheduler_big_lock_irqsave();
    Process *list = scheduler_get_process_list();
    if (list) {
        Process *curr = list;
        do {
            snap[count].pid = curr->pid;
            snap[count].parent_pid = curr->parent_pid;
            snap[count].uid = curr->uid;
            snap[count].state = curr->state;
            snap[count].priority = curr->priority;
            kstring::strncpy(snap[count].name, curr->name, 31);
            snap[count].name[31] = '\0';

            count++;
            curr = curr->next;
        } while (curr != list && count < max_count);
    }
    scheduler_big_unlock_irqrestore(sched_flags);

    STAC();
    kstring::memcpy(out, snap, count * sizeof(ProcessInfo));
    CLAC();
    free(snap);

    return count;
}

static uint64_t sys_getsysinfo(SystemProfile *out)
{
    if (!validate_user_ptr(out, sizeof(SystemProfile), true))
        return static_cast<uint64_t>(-1);

    extern const char *g_bootloader_name;
    extern const char *g_bootloader_version;

    SystemProfile profile = {};
    kstring::strncpy(profile.kernel_commit, GIT_COMMIT, sizeof(profile.kernel_commit) - 1);
    if (g_bootloader_name) {
        kstring::strncpy(profile.bootloader_name, g_bootloader_name, sizeof(profile.bootloader_name) - 1);
    }
    if (g_bootloader_version) {
        kstring::strncpy(profile.bootloader_version, g_bootloader_version, sizeof(profile.bootloader_version) - 1);
    }
    profile.timer_hz = timer_get_frequency();
    profile.cpu_count = g_cpu_online_count > 0 ? static_cast<uint32_t>(g_cpu_online_count) : 1u;
#ifdef DEBUG
    profile.kernel_build_debug = 1;
#else
    profile.kernel_build_debug = 0;
#endif

    STAC();
    *out = profile;
    CLAC();
    return 0;
}

[[nodiscard]] static uint64_t sys_set_quiet(bool quiet)
{
    // Symbols declared in include/kernel/debug.h
    g_boot_quiet = quiet;
#ifdef DEBUG
    bool enable_framebuffer_output = !quiet;
#else
    bool enable_framebuffer_output = false;
#endif
    g_boot_framebuffer_logging = enable_framebuffer_output;
    g_boot_user_stdout_to_framebuffer = enable_framebuffer_output;
    return 0;
}

extern "C" int64_t sys_mprotect(void *addr, size_t len, int prot)
{
    Process *current = process_get_current();
    if (!current)
        return -1;

    uint64_t start_addr = reinterpret_cast<uint64_t>(addr);
    if ((start_addr & 0xFFF) != 0)
        return -22; // EINVAL

    if (len == 0)
        return 0;

    // Guard the rounding: len in [2^64-4095, 2^64-1] wraps to a tiny value
    // and the syscall would silently succeed protecting nothing.
    if (len > UINT64_MAX - 4095)
        return -22; // EINVAL

    uint64_t rounded_len = (len + 4095) & ~4095ULL;
    uint64_t end_addr = 0;
    if (!checked_add_u64(start_addr, rounded_len, &end_addr) || end_addr >= USER_SPACE_MAX)
        return -22; // EINVAL

    uint64_t pte_flags = PTE_PRESENT | PTE_USER;
    if (prot & PROT_WRITE)
        pte_flags |= PTE_WRITABLE;
    if (!(prot & PROT_EXEC))
        pte_flags |= PTE_NX;

    // Coverage, metadata and present-PTE rewrites use one lock hold. File
    // mappings may be nonpresent; those pages inherit the new VMA flags on
    // their next fault instead of failing mprotect with ENOMEM.
    uint64_t sl_flags = spinlock_acquire_irqsave(current->vma_lock_ptr);
    uint64_t covered = start_addr;
    for (const VMA *curr = current->vmalist->head; curr && covered < end_addr; curr = curr->next) {
        if (curr->end <= covered)
            continue;
        if (curr->start > covered)
            break;
        covered = curr->end;
    }
    if (covered < end_addr) {
        spinlock_release_irqrestore(current->vma_lock_ptr, sl_flags);
        return -12; // ENOMEM
    }

    if (prot & PROT_WRITE) {
        for (const VMA *curr = current->vmalist->head; curr; curr = curr->next) {
            if (curr->start < end_addr && curr->end > start_addr && curr->type == VMAType::File && curr->backing_node &&
                curr->backing_shared && !curr->backing_shared_write) {
                spinlock_release_irqrestore(current->vma_lock_ptr, sl_flags);
                return -EACCES;
            }
        }
    }

    // Cut the overlapping VMAs at the range boundaries first, then re-
    // protect exactly the covered sub-range. Writing the flags to a whole
    // straddling VMA instead clobbers the mapping's remaining pages: a
    // sub-range PROT_NONE guard (pthread stacks) would strip PTE_WRITABLE
    // from the entire mapping's metadata, so every later write validation
    // into that mapping fails.
    if (!vma_split_range(&current->vmalist->head, start_addr, end_addr)) {
        spinlock_release_irqrestore(current->vma_lock_ptr, sl_flags);
        return -12; // ENOMEM
    }
    for (VMA *curr = current->vmalist->head; curr; curr = curr->next) {
        if (curr->start < end_addr && curr->end > start_addr) {
            // Preserve sharing and ownership: dropping SHARED would make the
            // next fork COW-downgrade a shared mapping; dropping EXTERNAL
            // would make teardown free device memory through the PMM.
            curr->flags = pte_flags | (curr->flags & (PTE_SHARED | PTE_EXTERNAL));
        }
    }
    bool changed = false;
    const VMA *vma = current->vmalist->head;
    for (uint64_t page_vaddr = start_addr; page_vaddr < end_addr; page_vaddr += 4096) {
        while (vma && vma->end <= page_vaddr)
            vma = vma->next;
        const uint64_t entry = vmm_get_pte_in(current->page_table, page_vaddr);
        if (!(entry & PTE_PRESENT))
            continue;
        const uint64_t phys = entry & 0x000FFFFFFFFFF000ULL;
        const uint64_t old_flags = entry & (0xFFFULL | PTE_NX | PTE_SHARED | PTE_EXTERNAL);
        uint64_t new_flags = pte_flags | (old_flags & (PTE_SHARED | PTE_EXTERNAL));
        if (vma && vma->type == VMAType::File && vma->backing_node && vma->backing_shared)
            new_flags &= ~PTE_WRITABLE; // first write marks the cache dirty
        // COW pages must not become writable in place while another address
        // space still references the frame. Their write fault performs COW.
        if ((new_flags & PTE_WRITABLE) && !(new_flags & PTE_SHARED) &&
            pmm_get_refcount(reinterpret_cast<void *>(phys)) > 1)
            new_flags &= ~PTE_WRITABLE;
        if (old_flags != new_flags) {
            vmm_replace_page_in(current->page_table, page_vaddr, phys, new_flags);
            changed = true;
        }
    }
    spinlock_release_irqrestore(current->vma_lock_ptr, sl_flags);
    if (changed)
        vmm_invalidate_tlb_range(start_addr, (end_addr - start_addr) / 4096);

    return 0;
}

// Rollback journal for sys_mmap: records the physical frame behind every
// PTE the install loop publishes, so a mid-install failure can release the
// frames only AFTER the vma lock is dropped and the one batched shootdown
// completed. A chunk is a single PMM frame (511 entries plus a link slot),
// so journal growth never needs contiguous memory and cannot fail while
// any non-contiguous frame remains - a large mapping must never fail
// because its bookkeeping did.
struct MmapRollbackJournal
{
    uint64_t head_phys;
    uint64_t cur_phys;
    uint64_t *cur_virt;
    size_t used;  // entries filled in the current chunk
    size_t total; // entries appended overall
};

static constexpr size_t k_journal_chunk_entries = 511;

[[nodiscard]] static bool mmap_journal_append(MmapRollbackJournal *journal, uint64_t phys)
{
    if (!journal->cur_phys) {
        uint64_t first = reinterpret_cast<uint64_t>(pmm_alloc_frame());
        if (!first)
            return false;
        journal->head_phys = first;
        journal->cur_phys = first;
        journal->cur_virt = reinterpret_cast<uint64_t *>(vmm_phys_to_virt(first));
        journal->used = 0;
    } else if (journal->used == k_journal_chunk_entries) {
        uint64_t next = reinterpret_cast<uint64_t>(pmm_alloc_frame());
        if (!next)
            return false;
        journal->cur_virt[k_journal_chunk_entries] = next;
        journal->cur_phys = next;
        journal->cur_virt = reinterpret_cast<uint64_t *>(vmm_phys_to_virt(next));
        journal->used = 0;
    }
    journal->cur_virt[journal->used++] = phys;
    journal->total++;
    return true;
}

static void mmap_journal_release_chunks(MmapRollbackJournal *journal)
{
    uint64_t chunk = journal->head_phys;
    while (chunk) {
        uint64_t *entries = reinterpret_cast<uint64_t *>(vmm_phys_to_virt(chunk));
        uint64_t next = entries[k_journal_chunk_entries];
        pmm_free_frame(reinterpret_cast<void *>(chunk));
        chunk = next;
    }
    journal->head_phys = 0;
    journal->cur_phys = 0;
    journal->cur_virt = nullptr;
    journal->used = 0;
    journal->total = 0;
}

// The SYS_MMAP install path's frame source. In debug builds this is also
// the fault-injection point for the rollback ktests (pmm stays clean of
// test hooks): when g_mmap_debug_fail_after is armed, the Nth allocation
// here fails.
[[nodiscard]] static void *mmap_alloc_frame_checked()
{
#ifdef DEBUG
    if (g_mmap_debug_fail_after > 0 && --g_mmap_debug_fail_after == 0)
        return nullptr;
#endif
    return pmm_alloc_frame();
}

#ifdef DEBUG
// ktest arming API for the fault hook above.
extern "C" void sys_mmap_debug_fail_after(uint64_t n)
{
    g_mmap_debug_fail_after = n;
}
#endif

// Tear down a half-installed mapping whose install loop stopped after
// journal->total pages. Runs while the caller still holds vma_lock_ptr:
// clearing the freshly-installed PTEs and removing the VMA must be atomic
// against fork's clone (which refcounts present leaves under this lock)
// and against a racing mmap re-using the range. NO TLB flush happens under
// the lock: vmm_invalidate_tlb_range blocks on cross-core acks, and a
// sibling spinning on this very lock with IRQs off can never service the
// shootdown IPI - the 40-round timeout panic (finding C1). After the
// release the order is fixed: ONE batched invalidate, then the futex
// notify (a waiter that wakes and re-reads its word must observe the
// unmapped state, and a recycled frame must not inherit stale waiters),
// then the frame release - freeing before the flush would let a
// reallocated frame be re-mapped while a stale translation lingers.
static void mmap_rollback_half_mapping(Process *p, uint64_t *pml4, uint64_t virt_start, uint64_t virt_end,
                                       MmapRollbackJournal *journal, uint64_t lock_flags, File *mapped_file)
{
    for (size_t j = 0; j < journal->total; j++)
        vmm_unmap_page_no_flush(pml4, virt_start + (j * 4096));
    VMA *retired = nullptr;
    vma_remove(&p->vmalist->head, virt_start, virt_end, &retired);
#ifdef DEBUG
    g_mmap_debug_rollback_seq = 1;
#endif
    spinlock_release_irqrestore(p->vma_lock_ptr, lock_flags);

    vmm_invalidate_tlb_range(virt_start, journal->total);
#ifdef DEBUG
    g_mmap_debug_rollback_seq = 2;
#endif

    // Notify and release per chunk run (entries inside a chunk are
    // contiguous): every frame is notified before it is freed, and no
    // frame returns to the PMM before the flush above completed.
    uint64_t chunk = journal->head_phys;
    size_t remaining = journal->total;
    while (chunk && remaining > 0) {
        uint64_t *entries = reinterpret_cast<uint64_t *>(vmm_phys_to_virt(chunk));
        const size_t count = remaining < k_journal_chunk_entries ? remaining : k_journal_chunk_entries;
        futex_notify_freed_frames(entries, count);
#ifdef DEBUG
        g_mmap_debug_notify_frames += count;
        g_mmap_debug_rollback_seq = 3;
#endif
        for (size_t i = 0; i < count; i++)
            pmm_free_frame(reinterpret_cast<void *>(entries[i]));
        remaining -= count;
        chunk = entries[k_journal_chunk_entries];
    }
    mmap_journal_release_chunks(journal);
#ifdef DEBUG
    g_mmap_debug_rollback_seq = 4;
#endif
    if (mapped_file)
        file_release(mapped_file);
    vma_free_all(retired);
}

extern "C" uint64_t sys_mmap_impl(uint64_t length_raw, uint64_t prot, uint64_t map_flags, int fd, uint64_t offset)
{
    size_t length = 0;
    if (!round_up_page_size(length_raw, &length))
        return static_cast<uint64_t>(-ENOMEM);

    Process *p = process_get_current();
    if (!p)
        return static_cast<uint64_t>(-ENOMEM);
    size_t num_pages = length / 4096;

    if ((offset & 0xFFFULL) != 0 || offset > static_cast<uint64_t>(INT64_MAX))
        return static_cast<uint64_t>(-EINVAL);
    if (offset > UINT64_MAX - length)
        return static_cast<uint64_t>(-ENOMEM);
    size_t page_offset = offset / 4096;

    uint64_t virt_start = 0x100000000ULL;

    // A regular file mapping retains its vnode through the VMA. Memfd keeps
    // its existing eager page-backed path. Neither becomes anonymous merely
    // because its descriptor type is unsupported.
    File *mapped_file = nullptr;
    bool backing_shared_write = false;
    if (fd >= 0) {
        if (fd >= MAX_OPEN_FILES)
            return static_cast<uint64_t>(-EBADF);
        File *candidate = fd_get(fd);
        if (!candidate || !candidate->vnode) {
            file_release(candidate);
            return static_cast<uint64_t>(-EBADF);
        }
        const uint32_t access = candidate->flags & O_ACCMODE;
        const bool shared = (map_flags & MAP_SHARED) != 0;
        const bool shared_write = shared && (prot & PROT_WRITE) != 0;
        const bool guarded_write = (candidate->flags & FILE_FLAG_STORAGE_GUARDED_WRITE) != 0;
        if (access == O_WRONLY ||
            (shared_write && (access == O_RDONLY || (guarded_write && !storage_writes_allowed())))) {
            file_release(candidate);
            return static_cast<uint64_t>(-EACCES);
        }
        const uint32_t mapping_kind = map_flags & (MAP_SHARED | MAP_PRIVATE);
        if (!is_memfd_vnode(candidate->vnode) && mapping_kind != MAP_SHARED && mapping_kind != MAP_PRIVATE) {
            file_release(candidate);
            return static_cast<uint64_t>(-EINVAL);
        }
        if (!is_memfd_vnode(candidate->vnode) && !vfs_mmap_supported(candidate->vnode)) {
            file_release(candidate);
            return static_cast<uint64_t>(-ENODEV);
        }
        mapped_file = candidate;
        backing_shared_write = shared && access != O_RDONLY && (!guarded_write || storage_writes_allowed());
    }
    VNode *memfd_node = mapped_file && is_memfd_vnode(mapped_file->vnode) ? mapped_file->vnode : nullptr;
    VNode *backing_node = mapped_file && !memfd_node ? mapped_file->vnode : nullptr;

    uint64_t *target_pml4 = p->page_table ? p->page_table : vmm_get_kernel_pml4();

    // Address selection, VMA publication, PTE installation and rollback
    // bookkeeping run under ONE continuous vma-lock hold: munmap clears
    // PTEs and fork's clone snapshots them under this same lock, so a
    // racing unmap can never steal the frames of a half-installed mapping
    // and the clone can never refcount a page the rollback is freeing. The
    // journal records every published PTE's frame so the rollback can drop
    // the lock BEFORE its single batched shootdown - never under it.
    MmapRollbackJournal journal = {};
    uint64_t vma_flags_lock = spinlock_acquire_irqsave(p->vma_lock_ptr);
    // VMAs are sorted. Once a collision advances virt_start past a node's
    // end, that node and every earlier node stay behind the probe, so the
    // first-fit walk never needs to restart at the list head.
    for (VMA *curr = p->vmalist->head; curr; curr = curr->next) {
        uint64_t probe_end = 0;
        if (!checked_add_u64(virt_start, length, &probe_end)) {
            spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags_lock);
            if (mapped_file)
                file_release(mapped_file);
            return static_cast<uint64_t>(-ENOMEM);
        }
        if (virt_start < curr->end && probe_end > curr->start) {
            if (curr->end > UINT64_MAX - 0xFFFULL) {
                spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags_lock);
                if (mapped_file)
                    file_release(mapped_file);
                return static_cast<uint64_t>(-ENOMEM);
            }
            virt_start = (curr->end + 0xFFFULL) & ~0xFFFULL;
        }
    }

    uint64_t virt_end = 0;
    if (!checked_add_u64(virt_start, length, &virt_end) || virt_end >= USER_STACK_TOP) {
        spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags_lock);
        if (mapped_file)
            file_release(mapped_file);
        return static_cast<uint64_t>(-ENOMEM);
    }

    uint64_t flags = PTE_PRESENT | PTE_USER;
    if (prot & 2)
        flags |= PTE_WRITABLE;
    // PROT_EXEC is opt-in like in sys_mprotect: without it every anonymous
    // mapping would be RWX, turning any userspace memory bug into a
    // code-reuse primitive.
    if (!(prot & 4))
        flags |= PTE_NX;

    // Publish the metadata before the PTEs: every rollback below removes
    // it again, and no other lock is held while we hold this one
    // (fd/memfd/pmm are leaves taken underneath).
    VMAType vma_type = VMAType::Data;
    if ((memfd_node || backing_node) && (map_flags & MAP_SHARED)) {
        flags |= PTE_SHARED;
        vma_type = VMAType::Shared;
    }

    if (backing_node) {
        // Regular files reserve their range now and populate on first fault.
        // The VMA takes its own vnode reference before the open-file one is
        // released, so close() never invalidates an established mapping.
        VMA *mapping = vma_add_file(&p->vmalist->head, virt_start, virt_end, flags, vma_type, backing_node, offset,
                                    backing_shared_write);
        spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags_lock);
        file_release(mapped_file);
        return mapping ? virt_start : static_cast<uint64_t>(-ENOMEM);
    }

    if (!vma_add(&p->vmalist->head, virt_start, virt_end, flags, vma_type)) {
        spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags_lock);
        if (mapped_file)
            file_release(mapped_file);
        return static_cast<uint64_t>(-ENOMEM);
    }

    if (memfd_node) {
        const bool is_shared = (map_flags & MAP_SHARED) != 0;

        for (size_t i = 0; i < num_pages; i++) {
            void *frame_ptr = nullptr;
            if (is_shared) {
                frame_ptr = memfd_get_page(memfd_node, page_offset + i);
                if (!frame_ptr)
                    goto rollback_memfd;
                pmm_refcount_inc(frame_ptr);
            } else {
                frame_ptr = mmap_alloc_frame_checked();
                if (!frame_ptr)
                    goto rollback_memfd;
                void *src_page = memfd_get_page(memfd_node, page_offset + i);
                if (src_page) {
                    kstring::memcpy(
                        reinterpret_cast<void *>(vmm_phys_to_virt(reinterpret_cast<uint64_t>(frame_ptr))),
                        reinterpret_cast<const void *>(vmm_phys_to_virt(reinterpret_cast<uint64_t>(src_page))), 4096);
                } else {
                    kstring::zero_memory(
                        reinterpret_cast<void *>(vmm_phys_to_virt(reinterpret_cast<uint64_t>(frame_ptr))), 4096);
                }
            }

            if (!mmap_journal_append(&journal, reinterpret_cast<uint64_t>(frame_ptr))) {
                // Journal chunk unavailable: frame_ptr is not mapped yet,
                // so no translation exists anywhere - releasing it under
                // this leaf-only hold is safe.
                pmm_free_frame(frame_ptr);
                goto rollback_memfd;
            }

            if (!vmm_map_page_in(target_pml4, virt_start + (i * 4096), reinterpret_cast<uint64_t>(frame_ptr), flags)
                     .ok()) {
                // The PTE was never written; the journal already holds
                // frame_ptr, so the rollback releases it with the rest
                // once the batched shootdown completed.
                goto rollback_memfd;
            }
        }

        spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags_lock);
        file_release(mapped_file);
        mmap_journal_release_chunks(&journal);
        asm volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
        return virt_start;

    rollback_memfd:
        mmap_rollback_half_mapping(p, target_pml4, virt_start, virt_end, &journal, vma_flags_lock, mapped_file);
        return static_cast<uint64_t>(-ENOMEM);
    }

    for (size_t i = 0; i < num_pages; i++) {
        void *new_frame = mmap_alloc_frame_checked();
        if (!new_frame)
            goto rollback_anon;
        if (!mmap_journal_append(&journal, reinterpret_cast<uint64_t>(new_frame))) {
            // Not mapped yet - safe to release under the leaf-only hold.
            pmm_free_frame(new_frame);
            goto rollback_anon;
        }
        if (!vmm_map_page_in(target_pml4, virt_start + (i * 4096), reinterpret_cast<uint64_t>(new_frame), flags).ok()) {
            goto rollback_anon;
        }
        kstring::zero_memory(reinterpret_cast<void *>(vmm_phys_to_virt(reinterpret_cast<uint64_t>(new_frame))), 4096);
    }

    spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags_lock);
    mmap_journal_release_chunks(&journal);
    asm volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    return virt_start;

rollback_anon:
    mmap_rollback_half_mapping(p, target_pml4, virt_start, virt_end, &journal, vma_flags_lock, nullptr);
    return static_cast<uint64_t>(-ENOMEM);
}

extern "C" int64_t sys_memfd_create(const char *name, unsigned int flags)
{
    (void)flags;
    char k_name[64];
    if (name) {
        if (!copy_string_from_user(name, k_name, sizeof(k_name) - 1))
            return -EFAULT;
    } else {
        kstring::strncpy(k_name, "anon", sizeof(k_name) - 1);
    }
    k_name[sizeof(k_name) - 1] = '\0';

    VNode *node = memfd_create_vnode(k_name);
    if (!node)
        return -ENOMEM;

    File *file = file_create(node, O_RDWR); // takes over the node reference
    if (!file) {
        vfs_close_vnode(node);
        return -ENOMEM;
    }
    const int fd = fd_install(file, 0, (flags & MFD_CLOEXEC) != 0);
    file_release(file);
    return fd;
}

extern "C" int64_t sys_ftruncate(int fd, uint64_t size)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    const int64_t res = vfs_file_truncate(file, size);
    file_release(file);
    return res;
}

// Repositions the per-file offset. SEEK_SET/CUR/END come from uapi/fcntl.h.
extern "C" int64_t sys_lseek(int fd, int64_t offset, int whence)
{
    return vfs_seek(fd, offset, whence);
}

// ---- Descriptor operations --------------------------------------------------

[[nodiscard]] static int64_t sys_fcntl(int fd, int cmd, uint64_t arg)
{
    Process *p = process_get_current();
    if (!p || !p->fdtab || fd < 0 || fd >= MAX_OPEN_FILES)
        return -EBADF;

    switch (cmd) {
        case F_DUPFD:
        case F_DUPFD_CLOEXEC: {
            if (arg >= static_cast<uint64_t>(MAX_OPEN_FILES))
                return -EINVAL;
            return fd_dup(fd, static_cast<int>(arg), cmd == F_DUPFD_CLOEXEC);
        }
        case F_GETFD:
        case F_SETFD: {
            // FD_CLOEXEC belongs to the descriptor, not to the open file.
            uint64_t flags = spinlock_acquire_irqsave(&p->fdtab->lock);
            FileDescriptor *desc = &p->fdtab->fds[fd];
            if (!desc->file) {
                spinlock_release_irqrestore(&p->fdtab->lock, flags);
                return -EBADF;
            }
            int64_t res = 0;
            if (cmd == F_GETFD)
                res = desc->flags;
            else
                desc->flags = static_cast<uint32_t>(arg) & FD_CLOEXEC;
            spinlock_release_irqrestore(&p->fdtab->lock, flags);
            return res;
        }
        case F_GETFL:
        case F_SETFL: {
            File *file = fd_get(fd);
            if (!file)
                return -EBADF;
            int64_t res = 0;
            if (cmd == F_GETFL) {
                res = file->flags & (O_ACCMODE | O_NONBLOCK | O_APPEND);
            } else {
                // Only O_NONBLOCK and O_APPEND may change after the open. The
                // flags live on the open file, so every descriptor sharing it
                // sees the change.
                constexpr uint32_t mask = O_NONBLOCK | O_APPEND;
                uint32_t cur = __atomic_load_n(&file->flags, __ATOMIC_RELAXED);
                uint32_t updated;
                do {
                    updated = (cur & ~mask) | (static_cast<uint32_t>(arg) & mask);
                } while (!__atomic_compare_exchange_n(&file->flags, &cur, updated, false, __ATOMIC_ACQ_REL,
                                                      __ATOMIC_RELAXED));
            }
            file_release(file);
            return res;
        }
        default:
            return -EINVAL;
    }
}

// A bounded kernel buffer for one staged transfer: the stack buffer while
// the request fits, otherwise one IO_CHUNK heap buffer for the whole call.
struct IoBounce
{
    uint8_t stack_buf[4096];
    uint8_t *data;
    size_t capacity;
    bool heap;

    explicit IoBounce(size_t needed) : data(stack_buf), capacity(sizeof(stack_buf)), heap(false)
    {
        if (needed > sizeof(stack_buf)) {
            data = static_cast<uint8_t *>(malloc(IO_CHUNK));
            if (data) {
                capacity = IO_CHUNK;
                heap = true;
            } else {
                capacity = 0;
            }
        }
    }
    ~IoBounce()
    {
        if (heap)
            free(data);
    }
};

// Transfers `count` bytes in bounded chunks through the bounce buffer.
// Returns the bytes moved, or a negative errno when nothing was moved.
[[nodiscard]] static int64_t io_chunked(File *file, char *user_buf, uint64_t count, bool writing)
{
    IoBounce bounce(count);
    if (bounce.capacity == 0)
        return -ENOMEM;

    // A regular file cannot block or return a short read before EOF, so a
    // read fills the whole request; streams return what one chunk yields.
    const bool complete = !writing && S_ISREG(file->vnode->mode);
    int64_t done = 0;
    while (static_cast<uint64_t>(done) < count) {
        uint64_t chunk = count - static_cast<uint64_t>(done);
        if (chunk > bounce.capacity)
            chunk = bounce.capacity;

        if (writing) {
            // SMAP stays open for the copy only: the device write may block.
            STAC();
            const bool copied = safe_copy_from_user(bounce.data, user_buf + done, static_cast<size_t>(chunk));
            CLAC();
            if (!copied) {
                if (done == 0)
                    done = -EFAULT;
                break;
            }
            const int64_t res = vfs_file_write(file, bounce.data, chunk);
            if (res < 0) {
                if (done == 0)
                    done = res;
                break;
            }
            done += res;
            if (res == 0)
                break; // no forward progress
        } else {
            const int64_t res = vfs_file_read(file, bounce.data, chunk);
            if (res < 0) {
                if (done == 0)
                    done = res;
                break;
            }
            if (res == 0)
                break; // EOF
            STAC();
            const bool copied = safe_copy_to_user(user_buf + done, bounce.data, static_cast<size_t>(res));
            CLAC();
            if (!copied) {
                if (done == 0)
                    done = -EFAULT;
                break;
            }
            done += res;
            if (!complete && static_cast<uint64_t>(res) < chunk)
                break; // short read from a stream: report what arrived
        }
    }
    return done;
}

// Gathering read / scattering write: the iovecs are transferred in order,
// stopping at the first short transfer, error or fault.
[[nodiscard]] static int64_t sys_readv_writev(int fd, const struct iovec *iov, int iovcnt, bool writing)
{
    if (iovcnt < 0 || iovcnt > 1024)
        return -EINVAL;
    if (iovcnt == 0)
        return 0;
    if (!iov || !validate_user_ptr(iov, static_cast<size_t>(iovcnt) * sizeof(struct iovec), false))
        return -EFAULT;

    struct iovec stack_iov[8];
    struct iovec *vec = stack_iov;
    if (static_cast<size_t>(iovcnt) * sizeof(struct iovec) > sizeof(stack_iov)) {
        vec = static_cast<struct iovec *>(malloc(static_cast<size_t>(iovcnt) * sizeof(struct iovec)));
        if (!vec)
            return -ENOMEM;
    }
    STAC();
    const bool copied = safe_copy_from_user(vec, iov, static_cast<size_t>(iovcnt) * sizeof(struct iovec));
    CLAC();
    if (!copied) {
        if (vec != stack_iov)
            free(vec);
        return -EFAULT;
    }

    File *file = fd_get(fd);
    if (!file) {
        if (vec != stack_iov)
            free(vec);
        return -EBADF;
    }

    int64_t total = 0;
    bool stop = false;
    for (int i = 0; i < iovcnt && !stop; i++) {
        if (vec[i].iov_len == 0)
            continue;
        const int64_t moved = io_chunked(file, static_cast<char *>(vec[i].iov_base), vec[i].iov_len, writing);
        if (moved < 0) {
            if (total == 0)
                total = moved;
            break;
        }
        total += moved;
        // A short transfer (EOF on a regular file, or a stream's single
        // chunk) ends the call: later buffers are left untouched.
        if (static_cast<uint64_t>(moved) < vec[i].iov_len)
            break;
    }

    file_release(file);
    if (vec != stack_iov)
        free(vec);
    return total;
}

[[nodiscard]] static int64_t sys_ioctl(int fd, uint64_t cmd, uint64_t arg)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    VNode *node = file->vnode;
    if (!node || !node->ops || !node->ops->ioctl) {
        file_release(file);
        return -ENOTTY;
    }
    const int64_t result = node->ops->ioctl(node, file, cmd, arg);
    file_release(file);
    return result;
}

[[nodiscard]] static int64_t sys_read(int fd, char *buf, uint64_t count)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    if (count == 0) {
        file_release(file);
        return 0;
    }
    if (!validate_user_ptr(buf, count, true)) {
        file_release(file);
        return -EFAULT;
    }
    const int64_t res = io_chunked(file, buf, count, false);
    file_release(file);
    return res;
}

[[nodiscard]] static int64_t sys_write(int fd, const char *buf, uint64_t count)
{
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;
    if (count == 0) {
        file_release(file);
        return 0;
    }
    if (!validate_user_ptr(buf, count, false)) {
        file_release(file);
        return -EFAULT;
    }
    const int64_t res = io_chunked(file, const_cast<char *>(buf), count, true);
    file_release(file);
    return res;
}

// pread64/pwrite64: a positioned transfer that leaves the file offset alone.
[[nodiscard]] static int64_t sys_pread_pwrite(int fd, char *buf, uint64_t count, int64_t offset, bool writing)
{
    if (count == 0)
        return 0;
    if (!validate_user_ptr(buf, count, !writing))
        return -EFAULT;
    File *file = fd_get(fd);
    if (!file)
        return -EBADF;

    IoBounce bounce(count);
    if (bounce.capacity == 0) {
        file_release(file);
        return -ENOMEM;
    }

    // Beyond the largest offset a signed 64-bit file position can name.
    if (offset < 0) {
        file_release(file);
        return -EINVAL;
    }
    uint64_t chunk = count < bounce.capacity ? count : bounce.capacity;
    int64_t res = 0;
    if (writing) {
        STAC();
        const bool copied = safe_copy_from_user(bounce.data, buf, static_cast<size_t>(chunk));
        CLAC();
        if (!copied)
            res = -EFAULT;
        else
            res = vfs_file_pwrite(file, bounce.data, chunk, offset);
    } else {
        res = vfs_file_pread(file, bounce.data, chunk, offset);
        if (res > 0) {
            STAC();
            const bool copied = safe_copy_to_user(buf, bounce.data, static_cast<size_t>(res));
            CLAC();
            if (!copied)
                res = -EFAULT;
        }
    }
    file_release(file);
    return res;
}

extern "C" uint64_t syscall_handler(uint64_t syscall_num, uint64_t arg1, uint64_t arg2, uint64_t arg3,
                                    SyscallFrame *frame)
{
    // Optional syscall tracing:
    // KLOG(LogModule::Kernel, LogLevel::Trace, "syscall: pid=%d num=%d args=(0x%llx, 0x%llx, 0x%llx)",
    //      process_get_current()->pid, (int)syscall_num, arg1, arg2, arg3);

    switch (syscall_num) {
        case SYS_READ:
            return static_cast<uint64_t>(sys_read(static_cast<int>(arg1), reinterpret_cast<char *>(arg2), arg3));
        case SYS_WRITE:
            return static_cast<uint64_t>(sys_write(static_cast<int>(arg1), reinterpret_cast<const char *>(arg2), arg3));
        case SYS_OPEN:
            return sys_open(reinterpret_cast<const char *>(arg1), (int)arg2, arg3);
        case SYS_ACCESS: {
            if ((arg2 & ~(R_OK | W_OK | X_OK)) != 0)
                return static_cast<uint64_t>(-EINVAL);
            char path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), path, sizeof(path) - 1))
                return static_cast<uint64_t>(-EFAULT);
            Process *current = process_get_current();
            if (!current)
                return static_cast<uint64_t>(-EPERM);
            char resolved[512];
            vfs_resolve_relative_path(current->cwd, path, resolved);
            return static_cast<uint64_t>(vfs_access(resolved, static_cast<int>(arg2)));
        }
        case SYS_TRUNCATE:
        case SYS_CHMOD:
        case SYS_CHOWN: {
            char path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), path, sizeof(path) - 1))
                return static_cast<uint64_t>(-EFAULT);
            Process *current = process_get_current();
            if (!current)
                return static_cast<uint64_t>(-EPERM);
            char resolved[512];
            vfs_resolve_relative_path(current->cwd, path, resolved);
            int64_t result = -EINVAL;
            if (syscall_num == SYS_TRUNCATE)
                result = vfs_truncate(resolved, arg2);
            else if (syscall_num == SYS_CHMOD)
                result = vfs_chmod(resolved, static_cast<mode_t>(arg2));
            else
                result = vfs_chown(resolved, static_cast<uid_t>(arg2), static_cast<gid_t>(arg3));
            return static_cast<uint64_t>(result);
        }
        case SYS_FCHMOD:
            return static_cast<uint64_t>(vfs_fchmod(static_cast<int>(arg1), static_cast<mode_t>(arg2)));
        case SYS_FCHOWN:
            return static_cast<uint64_t>(
                vfs_fchown(static_cast<int>(arg1), static_cast<uid_t>(arg2), static_cast<gid_t>(arg3)));
        case SYS_UTIMENSAT:
        case SYS_FUTIMENS: {
            // The two times, or a NULL pointer for the current time.
            struct timespec times[2];
            struct timespec *requested = nullptr;
            if (arg2 != 0) {
                if (!validate_user_ptr(reinterpret_cast<const void *>(arg2), sizeof(times), false))
                    return static_cast<uint64_t>(-EFAULT);
                KSTAC();
                const bool copied = safe_copy_from_user(times, reinterpret_cast<const void *>(arg2), sizeof(times));
                KCLAC();
                if (!copied)
                    return static_cast<uint64_t>(-EFAULT);
                requested = times;
            }
            if (syscall_num == SYS_FUTIMENS)
                return static_cast<uint64_t>(vfs_futimens(static_cast<int>(arg1), requested));
            // Paths are resolved from the working directory. There are no
            // symbolic links, so AT_SYMLINK_NOFOLLOW is accepted and ignored.
            if (arg3 != 0 && arg3 != static_cast<uint64_t>(AT_SYMLINK_NOFOLLOW))
                return static_cast<uint64_t>(-EINVAL);
            char path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), path, sizeof(path) - 1))
                return static_cast<uint64_t>(-EFAULT);
            Process *current = process_get_current();
            if (!current)
                return static_cast<uint64_t>(-EPERM);
            char resolved[512];
            vfs_resolve_relative_path(current->cwd, path, resolved);
            return static_cast<uint64_t>(vfs_utimens(resolved, requested));
        }
        case SYS_IOCTL:
            return static_cast<uint64_t>(sys_ioctl(static_cast<int>(arg1), arg2, arg3));
        case SYS_SIGACTION:
            return static_cast<uint64_t>(
                sys_rt_sigaction(static_cast<int>(arg1), reinterpret_cast<const struct sigaction *>(arg2),
                                 reinterpret_cast<struct sigaction *>(arg3), static_cast<size_t>(frame->arg4)));
        case SYS_SIGPROCMASK:
            return static_cast<uint64_t>(
                sys_rt_sigprocmask(static_cast<int>(arg1), reinterpret_cast<const sigset_t *>(arg2),
                                   reinterpret_cast<sigset_t *>(arg3), static_cast<size_t>(frame->arg4)));
        case SYS_SIGPENDING:
            return static_cast<uint64_t>(
                sys_rt_sigpending(reinterpret_cast<sigset_t *>(arg1), static_cast<size_t>(arg2)));
        case SYS_RT_SIGSUSPEND:
            return static_cast<uint64_t>(
                sys_rt_sigsuspend(reinterpret_cast<const sigset_t *>(arg1), static_cast<size_t>(arg2)));
        case SYS_SIGALTSTACK:
            return static_cast<uint64_t>(
                sys_sigaltstack(reinterpret_cast<const stack_t *>(arg1), reinterpret_cast<stack_t *>(arg2)));
        case SYS_TGKILL:
            return static_cast<uint64_t>(
                sys_tgkill(static_cast<int64_t>(arg1), static_cast<int64_t>(arg2), static_cast<int>(arg3)));
        case SYS_SIGRETURN:
            return static_cast<uint64_t>(sys_rt_sigreturn(frame));

        case SYS_CLOSE:
            return sys_close(static_cast<int>(arg1));
        case SYS_PIPE: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(int) * 2, true))
                return static_cast<uint64_t>(-EFAULT);

            int fds[2];
            const int res = pipe_create_fds(fds, false);
            if (res != 0)
                return static_cast<uint64_t>(static_cast<int64_t>(res));

            STAC();
            const bool copied = safe_copy_to_user(reinterpret_cast<void *>(arg1), fds, sizeof(fds));
            CLAC();
            if (!copied) {
                fd_close(fds[0]);
                fd_close(fds[1]);
                return static_cast<uint64_t>(-EFAULT);
            }
            return 0;
        }
        case SYS_DUP:
            return static_cast<uint64_t>(fd_dup(static_cast<int>(arg1), 0, false));
        case SYS_DUP2:
            return static_cast<uint64_t>(sys_dup2(static_cast<int>(arg1), static_cast<int>(arg2)));
        case SYS_FCNTL:
            return static_cast<uint64_t>(sys_fcntl(static_cast<int>(arg1), static_cast<int>(arg2), arg3));
        case SYS_READV:
            return static_cast<uint64_t>(sys_readv_writev(
                static_cast<int>(arg1), reinterpret_cast<const struct iovec *>(arg2), static_cast<int>(arg3), false));
        case SYS_WRITEV:
            return static_cast<uint64_t>(sys_readv_writev(
                static_cast<int>(arg1), reinterpret_cast<const struct iovec *>(arg2), static_cast<int>(arg3), true));
        case SYS_PREAD64:
            return static_cast<uint64_t>(sys_pread_pwrite(static_cast<int>(arg1), reinterpret_cast<char *>(arg2), arg3,
                                                          static_cast<int64_t>(frame->arg4), false));
        case SYS_PWRITE64:
            return static_cast<uint64_t>(sys_pread_pwrite(static_cast<int>(arg1), reinterpret_cast<char *>(arg2), arg3,
                                                          static_cast<int64_t>(frame->arg4), true));
        case SYS_FSTAT: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg2), sizeof(struct stat), true))
                return static_cast<uint64_t>(-EFAULT);
            File *file = fd_get(static_cast<int>(arg1));
            if (!file)
                return static_cast<uint64_t>(-EBADF);
            struct stat st = {};
            vfs_fill_stat(file->vnode, &st);
            file_release(file);
            STAC();
            const bool copied = safe_copy_to_user(reinterpret_cast<void *>(arg2), &st, sizeof(st));
            CLAC();
            return copied ? 0 : static_cast<uint64_t>(-EFAULT);
        }
        case SYS_GETCWD: {
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-EBADF);
            char cwd[512];
            const uint64_t lock_flags = spinlock_acquire_irqsave(&p->cwd_lock);
            kstring::memcpy(cwd, p->cwd, 256);
            cwd[255] = '\0';
            spinlock_release_irqrestore(&p->cwd_lock, lock_flags);
            const int realpath_result = vfs_realpath(cwd, cwd);
            if (realpath_result != 0)
                return static_cast<uint64_t>(realpath_result);

            const size_t len = kstring::strlen(cwd) + 1;
            if (arg1 == 0)
                return len; // size query
            if (arg2 < len)
                return static_cast<uint64_t>(-ERANGE);
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), len, true))
                return static_cast<uint64_t>(-EFAULT);
            STAC();
            const bool copied = safe_copy_to_user(reinterpret_cast<void *>(arg1), cwd, len);
            CLAC();
            return copied ? static_cast<uint64_t>(len) : static_cast<uint64_t>(-EFAULT);
        }
        case SYS_CHDIR: {
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-EBADF);
            char k_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), k_path, sizeof(k_path) - 1))
                return static_cast<uint64_t>(-EFAULT);
            char resolved[512];
            vfs_resolve_relative_path(p->cwd, k_path, resolved);
            int err = 0;
            VNode *node = vfs_lookup_vnode_ex(resolved, &err);
            if (!node)
                return static_cast<uint64_t>(-err);
            int res = 0;
            if (!node->is_dir)
                res = -ENOTDIR;
            else if (!vfs_check_permission(node, 1))
                res = -EACCES;
            vfs_close_vnode(node);
            if (res == 0)
                res = process_set_cwd(p, resolved);
            return static_cast<uint64_t>(res);
        }
        case SYS_GETTID:
            return process_get_current() ? process_get_current()->pid : 0;
        case SYS_GETPPID:
            return process_get_current() ? process_get_current()->parent_pid : 0;
        case SYS_GETDENTS64:
        case SYS_GETDENTS: {
            // getdents64: fill the caller's buffer with struct dirent records.
            if (arg3 == 0)
                return 0;
            if (!validate_user_ptr(reinterpret_cast<void *>(arg2), static_cast<size_t>(arg3), true))
                return static_cast<uint64_t>(-EFAULT);
            File *file = fd_get(static_cast<int>(arg1));
            if (!file)
                return static_cast<uint64_t>(-EBADF);

            uint8_t stack_buf[4096];
            uint8_t *kbuf = stack_buf;
            if (arg3 > sizeof(stack_buf)) {
                kbuf = static_cast<uint8_t *>(malloc(static_cast<size_t>(arg3)));
                if (!kbuf) {
                    file_release(file);
                    return static_cast<uint64_t>(-ENOMEM);
                }
            }
            int64_t res = vfs_file_getdents(file, kbuf, static_cast<size_t>(arg3));
            if (res > 0) {
                STAC();
                const bool ok = safe_copy_to_user(reinterpret_cast<void *>(arg2), kbuf, static_cast<size_t>(res));
                CLAC();
                if (!ok)
                    res = -EFAULT;
            }
            if (kbuf != stack_buf)
                free(kbuf);
            file_release(file);
            return static_cast<uint64_t>(res);
        }
        case SYS_GETPROCS:
            return sys_getprocs(reinterpret_cast<ProcessInfo *>(arg1), arg2);
        case SYS_GETPID: {
            // POSIX pid: the thread-group id, so every thread of a process
            // answers the same (SYS_GETTID names the calling thread).
            Process *p = process_get_current();
            return p ? p->leader_pid : 1;
        }
        case SYS_GETUID: {
            Process *p = process_get_current();
            return p ? __atomic_load_n(&p->uid, __ATOMIC_ACQUIRE) : 0;
        }
        case SYS_GETGID: {
            Process *p = process_get_current();
            return p ? p->gid : 0;
        }
        case SYS_UMASK: {
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-EPERM);
            const uint64_t flags = scheduler_big_lock_irqsave();
            const mode_t previous = p->umask;
            Process *member = scheduler_get_process_list();
            if (member) {
                Process *const first = member;
                do {
                    if (member->leader_pid == p->leader_pid)
                        __atomic_store_n(&member->umask, static_cast<mode_t>(arg1) & 0777u, __ATOMIC_RELEASE);
                    member = member->next;
                } while (member != first);
            }
            scheduler_big_unlock_irqrestore(flags);
            return previous;
        }
        case SYS_TIMES: {
            if (arg1 != 0 && !validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(struct tms), true))
                return static_cast<uint64_t>(-EFAULT);
            struct tms values = {};
            process_fill_times(&values);
            if (arg1 != 0) {
                STAC();
                const bool copied = safe_copy_to_user(reinterpret_cast<void *>(arg1), &values, sizeof(values));
                CLAC();
                if (!copied)
                    return static_cast<uint64_t>(-EFAULT);
            }
            return timer_get_ticks();
        }
        case SYS_YIELD:
            scheduler_yield();
            return 0;
        case SYS_SLEEP_MS:
            // Woken early when a signal targets the sleeper; the signal is
            // delivered on the return-to-user path.
            scheduler_sleep_ms(arg1);
            return 0;
        case SYS_NANOSLEEP:
            return static_cast<uint64_t>(sys_nanosleep(reinterpret_cast<const struct timespec *>(arg1),
                                                       reinterpret_cast<struct timespec *>(arg2)));
        case SYS_PAUSE:
            return static_cast<uint64_t>(sys_pause());
        case SYS_GETTIMEOFDAY:
            return static_cast<uint64_t>(
                sys_gettimeofday(reinterpret_cast<struct timeval *>(arg1), reinterpret_cast<struct timezone *>(arg2)));
        case SYS_CLOCK_GETTIME:
            return static_cast<uint64_t>(
                sys_clock_gettime(static_cast<int>(arg1), reinterpret_cast<struct timespec *>(arg2)));
        case SYS_GETITIMER:
            return static_cast<uint64_t>(
                sys_getitimer(static_cast<int>(arg1), reinterpret_cast<struct itimerval *>(arg2)));
        case SYS_SETITIMER:
            return static_cast<uint64_t>(sys_setitimer(static_cast<int>(arg1),
                                                       reinterpret_cast<const struct itimerval *>(arg2),
                                                       reinterpret_cast<struct itimerval *>(arg3)));
        case SYS_SETUID: {
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-EPERM);

            // Thread creation publishes under this same lock and refreshes
            // the new member's uid there. Thus a create either joins before
            // this scan and is updated, or inherits the dropped uid at
            // publication. Re-check root only after taking the lock so two
            // racing setuid calls cannot drop on one thread and restore root
            // on another.
            const uint64_t flags = scheduler_big_lock_irqsave();
            if (p->uid != 0) {
                scheduler_big_unlock_irqrestore(flags);
                return static_cast<uint64_t>(-EPERM);
            }
            Process *member = scheduler_get_process_list();
            if (member) {
                Process *const first = member;
                do {
                    if (member->leader_pid == p->leader_pid)
                        __atomic_store_n(&member->uid, static_cast<uint32_t>(arg1), __ATOMIC_RELEASE);
                    member = member->next;
                } while (member != first);
            }
            scheduler_big_unlock_irqrestore(flags);
            return 0;
        }
        case SYS_KILL:
            return static_cast<uint64_t>(sys_kill(static_cast<int64_t>(arg1), (int)arg2));
        case SYS_SETPGID:
            return static_cast<uint64_t>(process_setpgid(arg1, arg2));
        case SYS_SETSID:
            return static_cast<uint64_t>(process_setsid());
        case SYS_GETPGID:
            return static_cast<uint64_t>(process_getpgid(arg1));
        case SYS_GETSID:
            return static_cast<uint64_t>(process_getsid(arg1));
        case SYS_GETPGRP:
            return static_cast<uint64_t>(process_getpgid(0));
        case SYS_FORK:
            return process_fork(frame);
        case SYS_EXIT:
            process_exit(static_cast<int32_t>(arg1));
            return 0;
        case SYS_REBOOT:
            if (!syscall_caller_is_root())
                return static_cast<uint64_t>(-EPERM);
            system_reboot();
            return 0;
        case SYS_POWEROFF:
            if (!syscall_caller_is_root())
                return static_cast<uint64_t>(-EPERM);
            system_poweroff();
            return 0;
        case SYS_SET_QUIET:
            return sys_set_quiet(arg1 != 0);
        case SYS_GETSYSINFO:
            return sys_getsysinfo(reinterpret_cast<SystemProfile *>(arg1));
        case SYS_MMAP:
            return sys_mmap_impl(arg2, arg3, frame->arg4, static_cast<int>(frame->arg5), frame->arg6);
        case SYS_MUNMAP: {
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-1);
            if (!munmap_process_range(p, arg1, static_cast<size_t>(arg2))) {
#ifdef DEBUG
                KLOG(LogModule::Kernel, LogLevel::Warn, "munmap failed: pid=%llu(%s) addr=0x%llx len=0x%llx",
                     (unsigned long long)p->pid, p->name, (unsigned long long)arg1, (unsigned long long)arg2);
#endif
                return static_cast<uint64_t>(-1);
            }
            return 0;
        }
        case SYS_DISPLAY_GET_CAPS: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayCaps), true))
                return static_cast<uint64_t>(-1);
            DisplayCaps caps = {};
            if (!display_get_caps(&caps))
                return static_cast<uint64_t>(-1);
            STAC();
            *reinterpret_cast<DisplayCaps *>(arg1) = caps;
            CLAC();
            return 0;
        }
        case SYS_DISPLAY_GET_STATUS: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayStatus), true))
                return static_cast<uint64_t>(-1);
            DisplayStatus status = {};
            if (!display_get_status(&status))
                return static_cast<uint64_t>(-1);
            STAC();
            *reinterpret_cast<DisplayStatus *>(arg1) = status;
            CLAC();
            return 0;
        }
        case SYS_DISPLAY_QUERY_CONNECTORS: {
            size_t max_count = (size_t)arg2;
            size_t bytes = 0;
            if (!checked_mul_size(max_count, sizeof(DisplayConnectorInfo), &bytes))
                return static_cast<uint64_t>(-1);
            if (max_count != 0 && !validate_user_ptr(reinterpret_cast<void *>(arg1), bytes, true))
                return static_cast<uint64_t>(-1);

            DisplayConnectorInfo infos[4] = {};
            uint32_t copy_count = max_count > 4u ? 4u : (uint32_t)max_count;
            int count = display_query_connectors(infos, copy_count);
            if (count < 0)
                return static_cast<uint64_t>(-1);
            if (copy_count != 0) {
                uint32_t written = (uint32_t)count;
                if (written > copy_count)
                    written = copy_count;
                STAC();
                kstring::memcpy(reinterpret_cast<void *>(arg1), infos, (size_t)written * sizeof(DisplayConnectorInfo));
                CLAC();
            }
            return (uint64_t)count;
        }
        case SYS_DISPLAY_GET_MODES: {
            uint32_t connector_id = (uint32_t)arg1;
            size_t max_count = (size_t)arg3;
            size_t bytes = 0;
            if (!checked_mul_size(max_count, sizeof(DisplayMode), &bytes))
                return static_cast<uint64_t>(-1);
            if (max_count != 0 && !validate_user_ptr(reinterpret_cast<void *>(arg2), bytes, true))
                return static_cast<uint64_t>(-1);

            DisplayMode modes[32] = {};
            uint32_t copy_count = max_count > 32u ? 32u : (uint32_t)max_count;
            int count = display_get_modes(connector_id, modes, copy_count);
            if (count < 0)
                return static_cast<uint64_t>(-1);
            if (copy_count != 0) {
                uint32_t written = (uint32_t)count;
                if (written > copy_count)
                    written = copy_count;
                STAC();
                kstring::memcpy(reinterpret_cast<void *>(arg2), modes, (size_t)written * sizeof(DisplayMode));
                CLAC();
            }
            return (uint64_t)count;
        }
        case SYS_DISPLAY_SET_MODE: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayMode), false))
                return static_cast<uint64_t>(-1);
            DisplayMode mode = {};
            STAC();
            mode = *reinterpret_cast<const DisplayMode *>(arg1);
            CLAC();
            return display_set_mode(mode) ? 0 : static_cast<uint64_t>(-1);
        }
        case SYS_DISPLAY_ATOMIC_COMMIT: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayAtomicRequest), false))
                return static_cast<uint64_t>(-1);
            DisplayAtomicRequest request = {};
            STAC();
            request = *reinterpret_cast<const DisplayAtomicRequest *>(arg1);
            CLAC();
            return display_atomic_commit(request) ? 0 : static_cast<uint64_t>(-1);
        }
        case SYS_DISPLAY_BUFFER_CREATE: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayBufferCreate), true))
                return static_cast<uint64_t>(-1);

            DisplayBufferCreate request = {};
            STAC();
            request = *reinterpret_cast<const DisplayBufferCreate *>(arg1);
            CLAC();

            if (display_buffer_create(&request) != 0)
                return static_cast<uint64_t>(-1);

            STAC();
            *reinterpret_cast<DisplayBufferCreate *>(arg1) = request;
            CLAC();
            return 0;
        }
        case SYS_DISPLAY_BUFFER_MAP: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayBufferMap), true))
                return static_cast<uint64_t>(-1);

            DisplayBufferMap request = {};
            STAC();
            request = *reinterpret_cast<const DisplayBufferMap *>(arg1);
            CLAC();

            if (display_buffer_map(&request) != 0)
                return static_cast<uint64_t>(-1);

            STAC();
            *reinterpret_cast<DisplayBufferMap *>(arg1) = request;
            CLAC();
            return 0;
        }
        case SYS_DISPLAY_BUFFER_DESTROY:
            return display_buffer_destroy((DisplayBufferHandle)arg1) ? 0 : static_cast<uint64_t>(-1);
        case SYS_DISPLAY_BUFFER_SET_WM_ACCESS:
            return display_buffer_set_wm_access((DisplayBufferHandle)arg1, arg2 != 0) ? 0 : static_cast<uint64_t>(-1);
        case SYS_DISPLAY_SURFACE_IMPORT: {
            if (arg1 == 0 || arg2 == 0)
                return static_cast<uint64_t>(-1);
            if (!validate_user_ptr(reinterpret_cast<const void *>(arg1), sizeof(DisplaySurfaceImport), false) ||
                !validate_user_ptr(reinterpret_cast<void *>(arg2), sizeof(DisplaySurface), true)) {
                return static_cast<uint64_t>(-1);
            }
            Process *process = process_get_current();
            if (!process)
                return static_cast<uint64_t>(-1);

            DisplaySurfaceImport request = {};
            DisplaySurface surface = {};
            STAC();
            request = *reinterpret_cast<const DisplaySurfaceImport *>(arg1);
            CLAC();
            if (!display_import_surface(process->pid, request, &surface))
                return static_cast<uint64_t>(-1);
            STAC();
            *reinterpret_cast<DisplaySurface *>(arg2) = surface;
            CLAC();
            return 0;
        }
        case SYS_DISPLAY_PRESENT: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayPresentRequest), false))
                return static_cast<uint64_t>(-1);

            DisplayPresentRequest request = {};
            STAC();
            request = *reinterpret_cast<const DisplayPresentRequest *>(arg1);
            CLAC();

            if (request.rect_count > 128)
                return static_cast<uint64_t>(-1);

            DisplayCaps caps = {};
            if (!display_get_caps(&caps))
                return static_cast<uint64_t>(-1);

            Rect rects[128] = {};
            if (request.rect_count > 0) {
                size_t rect_bytes = (size_t)request.rect_count * sizeof(Rect);
                if (!validate_user_ptr(request.rects, rect_bytes, false))
                    return static_cast<uint64_t>(-1);
                STAC();
                kstring::memcpy(rects, request.rects, rect_bytes);
                CLAC();
                request.rects = rects;
            }

            if (!validate_display_buffer_access(request, caps.width, caps.height))
                return static_cast<uint64_t>(-1);

            STAC();
            uint32_t completed = display_present(request);
            CLAC();
            return completed;
        }
        case SYS_DISPLAY_COMPOSE_SUBMIT: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayComposeRequest), false))
                return static_cast<uint64_t>(-1);

            DisplayComposeRequest request = {};
            STAC();
            request = *reinterpret_cast<const DisplayComposeRequest *>(arg1);
            CLAC();

            if (!request.layers || request.layer_count == 0 || request.layer_count > 32u)
                return static_cast<uint64_t>(-1);
            if (!validate_user_ptr(request.layers, (size_t)request.layer_count * sizeof(DisplayComposeLayer), false))
                return static_cast<uint64_t>(-1);

            DisplayComposeLayer layers[32] = {};
            STAC();
            kstring::memcpy(layers, request.layers, (size_t)request.layer_count * sizeof(DisplayComposeLayer));
            CLAC();
            request.layers = layers;

            Rect damage_rects[32] = {};
            if (request.damage_rect_count > 32u)
                return static_cast<uint64_t>(-1);
            if (request.damage_rect_count > 0) {
                if (!request.damage_rects ||
                    !validate_user_ptr(request.damage_rects, (size_t)request.damage_rect_count * sizeof(Rect), false)) {
                    return static_cast<uint64_t>(-1);
                }
                STAC();
                kstring::memcpy(damage_rects, request.damage_rects, (size_t)request.damage_rect_count * sizeof(Rect));
                CLAC();
                request.damage_rects = damage_rects;
            }

            return display_compose_submit(request);
        }
        case SYS_DISPLAY_WAIT:
            return display_wait();
        case SYS_DISPLAY_EVENT_WAIT: {
            // arg2: 0 = poll, UINT64_MAX = block forever, else timeout in ms.
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(DisplayEvent), true))
                return static_cast<uint64_t>(-1);

            DisplayEvent event = {};
            if (!display_event_wait_timeout(&event, arg2))
                return static_cast<uint64_t>(-1);

            STAC();
            *reinterpret_cast<DisplayEvent *>(arg1) = event;
            CLAC();
            return 0;
        }
        case SYS_FB_INFO: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), 16, true))
                return static_cast<uint64_t>(-1);
            extern const BootFramebuffer *g_framebuffer;
            if (!g_framebuffer)
                return static_cast<uint64_t>(-1);
            STAC();
            uint32_t *info = reinterpret_cast<uint32_t *>(arg1);
            info[0] = static_cast<uint32_t>(g_framebuffer->width);
            info[1] = static_cast<uint32_t>(g_framebuffer->height);
            info[2] = static_cast<uint32_t>(g_framebuffer->pitch);
            info[3] = static_cast<uint32_t>(g_framebuffer->bpp);
            CLAC();
            return 0;
        }
        case SYS_FB_MMAP: {
            extern const BootFramebuffer *g_framebuffer;
            if (!g_framebuffer)
                return static_cast<uint64_t>(-1);
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-1);

            uint64_t virt_addr = reinterpret_cast<uint64_t>(g_framebuffer->address);
            size_t size = 0;
            if (!checked_mul_size((size_t)g_framebuffer->pitch, (size_t)g_framebuffer->height, &size) ||
                size > SIZE_MAX - 0xFFFULL)
                return static_cast<uint64_t>(-1);
            size_t num_pages = (size + 0xFFF) / 0x1000;

            uint64_t virt_start = 0x200000000ULL; // Dedicated region for FB mapping
            uint64_t flags = PTE_PRESENT | PTE_USER | PTE_WRITABLE | PTE_WC | PTE_SHARED | PTE_EXTERNAL;

            // Idempotent: a second call returns the existing mapping instead
            // of failing on already-present PTEs.
            uint64_t chk_flags = spinlock_acquire_irqsave(p->vma_lock_ptr);
            VMA *existing_fb = vma_find(p->vmalist->head, virt_start);
            if (existing_fb) {
                const bool same_mapping = existing_fb->start == virt_start && existing_fb->end >= virt_start + size &&
                                          (existing_fb->flags & PTE_SHARED);
                spinlock_release_irqrestore(p->vma_lock_ptr, chk_flags);
                return same_mapping ? virt_start : static_cast<uint64_t>(-1);
            }

            // Publish the VMA and install the PTEs under one continuous lock
            // hold, same as the SHM path: a racing munmap or fork clone
            // serializes here instead of tearing the half-installed mapping.
            if (!vma_add(&p->vmalist->head, virt_start, virt_start + size, flags, VMAType::Shared)) {
                spinlock_release_irqrestore(p->vma_lock_ptr, chk_flags);
                return static_cast<uint64_t>(-1);
            }

            for (size_t i = 0; i < num_pages; i++) {
                uint64_t phys = vmm_virt_to_phys(virt_addr + (i * 0x1000));
                if (phys) {
                    if (!vmm_map_page_in(p->page_table, virt_start + (i * 0x1000), phys, flags).ok()) {
                        // Roll back the pages already installed so a retry can
                        // start from a clean slate. Clear under the lock with
                        // no flush, then ONE batched invalidate after the
                        // release - never a shootdown under vma_lock_ptr
                        // (finding C1). No frames are released here: the FB
                        // phys belongs to the device, not the PMM.
                        for (size_t j = 0; j < i; j++) {
                            vmm_unmap_page_no_flush(p->page_table, virt_start + (j * 0x1000));
                        }
                        vma_remove(&p->vmalist->head, virt_start, virt_start + size);
                        spinlock_release_irqrestore(p->vma_lock_ptr, chk_flags);
                        vmm_invalidate_tlb_range(virt_start, i);
                        return static_cast<uint64_t>(-1);
                    }
                }
            }
            spinlock_release_irqrestore(p->vma_lock_ptr, chk_flags);

            asm volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
            return virt_start;
        }
        case SYS_FB_FLUSH: {
            // Flush Write-Combining buffers to ensure all pixels reach the screen
            asm volatile("sfence" ::: "memory");
            return 0;
        }
        case SYS_FB_BLIT: {
            if (!validate_user_ptr(reinterpret_cast<const void *>(arg1), static_cast<size_t>(arg2), false))
                return static_cast<uint64_t>(-1);

            extern const BootFramebuffer *g_framebuffer;
            if (!g_framebuffer)
                return static_cast<uint64_t>(-1);

            size_t size = static_cast<size_t>(arg2);
            size_t fb_size = 0;
            if (!checked_mul_size((size_t)g_framebuffer->pitch, (size_t)g_framebuffer->height, &fb_size))
                return static_cast<uint64_t>(-1);
            if (size > fb_size)
                size = fb_size;

            const uint8_t *src = reinterpret_cast<const uint8_t *>(arg1);
            uint8_t *dest = reinterpret_cast<uint8_t *>(g_framebuffer->address);

            STAC();
            // Pre-fault all source pages to avoid page faults during VRAM copy
            for (size_t i = 0; i < size; i += 4096) {
                volatile uint8_t dummy = src[i];
                (void)dummy;
            }
            if (size != 0) {
                volatile uint8_t dummy = src[size - 1];
                (void)dummy;
            }

            uint32_t height = static_cast<uint32_t>(g_framebuffer->height);
            uint32_t width = static_cast<uint32_t>(g_framebuffer->width);
            uint32_t pitch = static_cast<uint32_t>(g_framebuffer->pitch);
            const size_t row_bytes = static_cast<size_t>(width) * 4;
            // Row copies instead of per-pixel volatile stores. Interrupts stay
            // ENABLED: this copy touches no shared kernel state, and disabling
            // IRQs for a full-frame VRAM blit stalled input and timers.
            for (uint32_t y = 0; y < height; y++) {
                kstring::memcpy(dest + static_cast<size_t>(y) * pitch, src + static_cast<size_t>(y) * pitch, row_bytes);
            }
            CLAC();

            asm volatile("sfence" ::: "memory");
            return 0;
        }
        case SYS_FB_BLIT_RECT: {
            extern const BootFramebuffer *g_framebuffer;
            if (!g_framebuffer)
                return static_cast<uint64_t>(-1);

            uint32_t *src_buf = reinterpret_cast<uint32_t *>(arg1);
            uint32_t x = (uint32_t)arg2;
            uint32_t y = (uint32_t)arg3;
            uint32_t w = (uint32_t)frame->arg4;
            uint32_t h = (uint32_t)frame->arg5;
            uint32_t stride = (uint32_t)frame->arg6;

            if (stride == 0)
                stride = w;

            // Bounds check
            if (x >= g_framebuffer->width || y >= g_framebuffer->height)
                return 0;
            if ((uint64_t)x + w > g_framebuffer->width)
                w = (uint32_t)(g_framebuffer->width - x);
            if ((uint64_t)y + h > g_framebuffer->height)
                h = (uint32_t)(g_framebuffer->height - y);

            if (w == 0 || h == 0)
                return 0;
            if (stride < w)
                return static_cast<uint64_t>(-1); // Prevent buffer over-read

            // Validate user buffer access - use the actual accessed range
            size_t last_row_words = 0;
            size_t last_row_bytes = 0;
            size_t row_bytes = 0;
            size_t access_size = 0;
            if (!checked_mul_size((size_t)(h - 1), (size_t)stride, &last_row_words) ||
                !checked_mul_size(last_row_words, sizeof(uint32_t), &last_row_bytes) ||
                !checked_mul_size((size_t)w, sizeof(uint32_t), &row_bytes) ||
                !checked_add_size(last_row_bytes, row_bytes, &access_size)) {
                return static_cast<uint64_t>(-1);
            }
            if (!validate_user_ptr(src_buf, access_size, false)) {
                KLOG(LogModule::Kernel, LogLevel::Error, "FB_BLIT_RECT: validation failed; src=%p w=%u h=%u stride=%u",
                     src_buf, w, h, stride);
                return static_cast<uint64_t>(-1);
            }

            // Final blit implementation (v13 SSE2)

            uint32_t fb_stride = g_framebuffer->pitch / 4;
            uint32_t *dest_buf = reinterpret_cast<uint32_t *>(g_framebuffer->address);

            STAC();
            // Pre-fault the source buffer to avoid take faults during the blit loop
            for (size_t i = 0; i < access_size; i += 4096) {
                volatile uint32_t dummy = reinterpret_cast<volatile uint32_t *>(src_buf)[i / 4];
                (void)dummy;
            }

            // Ensure userspace writes to the backbuffer are globally visible before we read them
            asm volatile("sfence" ::: "memory");

            // Copy whole rows instead of per-pixel stores; this is the hot path for cursor
            // motion and hover effects, especially on high-resolution framebuffers.
            for (uint32_t py = 0; py < h; py++) {
                uint32_t *d_row = &dest_buf[(y + py) * fb_stride + x];
                uint32_t *s_row = &src_buf[py * stride];
                kstring::memcpy(d_row, s_row, (size_t)w * 4);
            }
            CLAC();

            // Minimal post-blit safety
            asm volatile("sfence" ::: "memory");
            return 0;
        }
        case SYS_EXEC:
            return static_cast<uint64_t>(do_execve(reinterpret_cast<const char *>(arg1),
                                                   reinterpret_cast<const char *const *>(arg2),
                                                   reinterpret_cast<const char *const *>(arg3), frame));
        case SYS_WAIT4: {
            if (arg2 != 0 && !validate_user_ptr(reinterpret_cast<void *>(arg2), sizeof(int32_t), true))
                return static_cast<uint64_t>(-EFAULT);
            int32_t status = 0;
            int64_t waited =
                process_waitpid(static_cast<int64_t>(arg1), arg2 != 0 ? &status : nullptr, static_cast<int>(arg3));
            if (waited >= 0 && arg2 != 0) {
                STAC();
                const bool copied = safe_copy_to_user(reinterpret_cast<void *>(arg2), &status, sizeof(status));
                CLAC();
                if (!copied)
                    return static_cast<uint64_t>(-EFAULT);
            }
            return static_cast<uint64_t>(waited);
        }
        case SYS_THREAD_JOIN:
            return static_cast<uint64_t>(sys_thread_join(arg1, reinterpret_cast<uint64_t *>(arg2)));
        case SYS_GETTIME: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(SysTime), true))
                return static_cast<uint64_t>(-1);
            // Local wall clock: RTC + NTP offset + display zone (wallclock.h).
            RTCTime rtc;
            wallclock_get_local(&rtc);
            SysTime out_time = {};
            out_time.year = rtc.year;
            out_time.month = rtc.month;
            out_time.day = rtc.day;
            out_time.hour = rtc.hour;
            out_time.minute = rtc.minute;
            out_time.second = rtc.second;
            STAC();
            *reinterpret_cast<SysTime *>(arg1) = out_time;
            CLAC();
            return 0;
        }
        case SYS_GET_TSC_FREQ: {
            return timer_tsc_freq_hz() / 1000000ULL;
        }
        case SYS_GETRANDOM: {
            size_t len = static_cast<size_t>(arg2);
            if (len == 0)
                return 0;
            if (len > 65536 || !validate_user_ptr(reinterpret_cast<void *>(arg1), len, true))
                return static_cast<uint64_t>(-1);

            STAC();
            auto *out = reinterpret_cast<uint8_t *>(arg1);
            size_t pos = 0;
            while (pos < len) {
                uint64_t r = random_next_u64();
                size_t chunk = len - pos;
                if (chunk > sizeof(r))
                    chunk = sizeof(r);
                for (size_t i = 0; i < chunk; i++) {
                    const unsigned shift = static_cast<unsigned>(i * 8u);
                    out[pos + i] = static_cast<uint8_t>((r >> shift) & 0xFFu);
                }
                pos += chunk;
            }
            CLAC();
            return static_cast<uint64_t>(len);
        }
        case SYS_GETUPTIME:
            return timer_get_ticks() / (timer_get_frequency() ? timer_get_frequency() : 1);
        case SYS_GET_TICKS:
            return timer_get_ticks();
        case SYS_GET_EVENT: {
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-1);

            while (true) {
                Event ev = {};
                // Fast path: deliver an already-queued event without re-pumping
                // input. pump_events() drains USB, walks the process list under
                // the scheduler lock and snapshots the mouse; running it for every
                // event of a burst multiplied that cost by the burst length. Only
                // pump when the queue is empty, so delivery order is unchanged.
                bool have = event_poll(p->event_queue, ev);
                if (!have) {
                    pump_events();
                    have = event_poll(p->event_queue, ev);
                }
                if (have) {
                    if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(Event), true))
                        return static_cast<uint64_t>(-1);
                    STAC();
                    *reinterpret_cast<Event *>(arg1) = ev;
                    CLAC();
                    return 1;
                }

                if (arg2 == 0)
                    return 0; // Non-blocking

                // A pending fatal signal must break the block; otherwise a
                // process waiting on a quiet queue is effectively unkillable.
                if (scheduler_fatal_signal_pending(p))
                    return static_cast<uint64_t>(-4); // -EINTR

                const uint64_t irq_flags = interrupts_save_disable();
                if (event_poll(p->event_queue, ev)) {
                    interrupts_restore(irq_flags);
                    if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(Event), true))
                        return static_cast<uint64_t>(-1);
                    STAC();
                    *reinterpret_cast<Event *>(arg1) = ev;
                    CLAC();
                    return 1;
                }
                // Queued sleep with a lost-wakeup guard: a poster that
                // enqueued its event between the poll above and the queue
                // push is seen by the recheck (both sides serialize on
                // g_sched_lock) and we never sleep.
                scheduler_wait_rechecked(
                    &p->event_wait_queue, nullptr,
                    [](void *raw) -> bool { return !event_empty(static_cast<Process *>(raw)->event_queue); }, p);
                interrupts_restore(irq_flags);
            }
        }
        case SYS_POST_EVENT: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg2), sizeof(Event), false))
                return static_cast<uint64_t>(-1);

            Event ev;
            STAC();
            ev = *reinterpret_cast<Event *>(arg2);
            CLAC();

            // Push-and-wake under the scheduler lock so the target cannot be
            // reaped between the lookup and the use of its event queue.
            // event_enqueue, not event_push: the latter would re-enter
            // g_sched_lock via scheduler_notify_input_waiters() and deadlock.
            const uint64_t sched_flags = scheduler_big_lock_irqsave();
            Process *target = process_find_by_pid_locked(arg1);
            if (!target) {
                scheduler_big_unlock_irqrestore(sched_flags);
                return static_cast<uint64_t>(-1);
            }
            event_enqueue(target->event_queue, ev);
            const int woken = scheduler_wake_all_locked(&target->event_wait_queue);
            scheduler_big_unlock_irqrestore(sched_flags);
            if (woken > 0)
                scheduler_notify_idle_cpus();
            return 0;
        }
        case SYS_GUI_REGISTER_WM: {
            Process *p = process_get_current();
            if (!p || __atomic_load_n(&p->uid, __ATOMIC_ACQUIRE) != 0)
                return static_cast<uint64_t>(-EPERM);
            gui_set_wm_pid(p->pid);
            scheduler_boost_process_priority(p, 0);
            return 0;
        }
        case SYS_GUI_SET_FOCUS: {
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-1);
            uint64_t wm_pid = gui_get_wm_pid();
            if (wm_pid != 0 && p->pid != wm_pid)
                return static_cast<uint64_t>(-1);
            if (arg1 == 0) {
                gui_set_focus_pid(0);
                return 0;
            }
            const uint64_t focus_flags = scheduler_big_lock_irqsave();
            Process *target = process_find_by_pid_locked(arg1);
            if (!target) {
                scheduler_big_unlock_irqrestore(focus_flags);
                return static_cast<uint64_t>(-1);
            }
            gui_set_focus_pid(target->pid);
            scheduler_boost_process_priority_under_lock(target, 0);
            scheduler_big_unlock_irqrestore(focus_flags);
            return 0;
        }
        case SYS_GETMEMINFO: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(MemInfo), true))
                return static_cast<uint64_t>(-1);
            MemInfo info = {};
            info.total_kb = pmm_get_total_memory() / 1024;
            info.free_kb = pmm_get_free_memory() / 1024;
            info.used_kb = info.total_kb - info.free_kb;
            info.heap_total_kb = 0;
            info.heap_used_kb = 0;
            STAC();
            *reinterpret_cast<MemInfo *>(arg1) = info;
            CLAC();
            return 0;
        }

        case SYS_SOUND_PLAY: {
            char k_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), k_path, 511))
                return static_cast<uint64_t>(-1);
            if (kstring::strstr(k_path, ".wav"))
                sound_play_wav_file(k_path);
            else if (kstring::strstr(k_path, ".mp3"))
                sound_play_mp3_file(k_path);
            else
                sound_play_pcm_file(k_path);
            return 0;
        }
        case SYS_SOUND_WRITE: {
            if (!validate_user_ptr(reinterpret_cast<const void *>(arg1), static_cast<size_t>(arg2), false))
                return static_cast<uint64_t>(-1);
            // Streaming-only: with no stream open the write fails instead
            // of silently falling into legacy whole-buffer playback — a
            // writer whose stream was just stopped (seek/stop/another
            // opener) must observe the failure, not blast a raw chunk
            // through the whole-buffer path. Whole-file playback belongs
            // to SYS_SOUND_PLAY.
            if (!sound_stream_active())
                return static_cast<uint64_t>(-1);
            // Blocks until every byte is queued in the kernel ring.
            // Returns the byte count on success; any failure (stream
            // stopped under the writer, fatal signal) folds to the
            // classic-call -1.
            int64_t written = sound_stream_write(reinterpret_cast<const void *>(arg1), static_cast<uint32_t>(arg2));
            if (written < 0)
                return static_cast<uint64_t>(-1);
            return static_cast<uint64_t>(written);
        }
        case SYS_SOUND_CONFIG: {
            // arg1: sample_rate, arg2: channels, arg3: bits_per_sample
            if (arg1 > 0)
                sound_set_sample_rate(static_cast<uint32_t>(arg1));
            if (arg2 > 0)
                sound_set_channels(static_cast<uint8_t>(arg2));
            if (arg3 > 0)
                sound_set_bits_per_sample(static_cast<uint8_t>(arg3));
            return 0;
        }
        case SYS_STAT:
        case SYS_LSTAT: // no symbolic links yet, so lstat is stat
        {
            char k_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), k_path, sizeof(k_path) - 1))
                return static_cast<uint64_t>(-EFAULT);
            if (!validate_user_ptr(reinterpret_cast<void *>(arg2), sizeof(struct stat), true))
                return static_cast<uint64_t>(-EFAULT);
            struct stat st = {};
            const int res = syscall_num == SYS_LSTAT ? vfs_lstat(k_path, &st) : vfs_stat(k_path, &st);
            if (res == 0) {
                STAC();
                const bool copied = safe_copy_to_user(reinterpret_cast<void *>(arg2), &st, sizeof(st));
                CLAC();
                if (!copied)
                    return static_cast<uint64_t>(-EFAULT);
            }
            return static_cast<uint64_t>(res);
        }
        case SYS_STATFS: {
            char k_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), k_path, sizeof(k_path) - 1))
                return static_cast<uint64_t>(-EFAULT);
            if (!validate_user_ptr(reinterpret_cast<void *>(arg2), sizeof(struct statfs), true))
                return static_cast<uint64_t>(-EFAULT);
            struct statfs stats = {};
            const int res = vfs_statfs(k_path, &stats);
            if (res == 0) {
                STAC();
                const bool copied = safe_copy_to_user(reinterpret_cast<void *>(arg2), &stats, sizeof(stats));
                CLAC();
                if (!copied)
                    return static_cast<uint64_t>(-EFAULT);
            }
            return static_cast<uint64_t>(res);
        }
        case SYS_MKDIR: {
            char k_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), k_path, 511))
                return static_cast<uint64_t>(-1);
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-1);
            char resolved[512];
            vfs_resolve_relative_path(p->cwd, k_path, resolved);
            return static_cast<uint64_t>(vfs_mkdir(resolved, static_cast<mode_t>(arg2)));
        }
        case SYS_UNLINK: {
            char k_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), k_path, 511))
                return static_cast<uint64_t>(-1);
            Process *p = process_get_current();
            if (!p || k_path[0] == '\0')
                return static_cast<uint64_t>(-1);
            char resolved[512];
            vfs_resolve_relative_path(p->cwd, k_path, resolved);
            if (resolved[0] == '\0' || (resolved[0] == '/' && resolved[1] == '\0'))
                return static_cast<uint64_t>(-1);
            return static_cast<uint64_t>(vfs_unlink(resolved));
        }
        case SYS_RMDIR: {
            char k_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), k_path, 511))
                return static_cast<uint64_t>(-1);
            Process *p = process_get_current();
            if (!p || k_path[0] == '\0')
                return static_cast<uint64_t>(-1);
            char resolved[512];
            vfs_resolve_relative_path(p->cwd, k_path, resolved);
            if (resolved[0] == '\0' || (resolved[0] == '/' && resolved[1] == '\0'))
                return static_cast<uint64_t>(-1);
            return static_cast<uint64_t>(vfs_rmdir(resolved));
        }
        case SYS_RENAME: {
            char old_path[512];
            char new_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), old_path, 511) ||
                !copy_string_from_user(reinterpret_cast<const char *>(arg2), new_path, 511))
                return static_cast<uint64_t>(-1);
            Process *p = process_get_current();
            if (!p || old_path[0] == '\0' || new_path[0] == '\0')
                return static_cast<uint64_t>(-1);
            char resolved_old[512];
            char resolved_new[512];
            vfs_resolve_relative_path(p->cwd, old_path, resolved_old);
            vfs_resolve_relative_path(p->cwd, new_path, resolved_new);
            return static_cast<uint64_t>(vfs_rename(resolved_old, resolved_new));
        }
        case SYS_LINK: {
            char old_path[512];
            char new_path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), old_path, 511) ||
                !copy_string_from_user(reinterpret_cast<const char *>(arg2), new_path, 511))
                return static_cast<uint64_t>(-EFAULT);
            return static_cast<uint64_t>(vfs_link(old_path, new_path));
        }
        case SYS_SYMLINK: {
            char target[512];
            char linkpath[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), target, 511) ||
                !copy_string_from_user(reinterpret_cast<const char *>(arg2), linkpath, 511))
                return static_cast<uint64_t>(-EFAULT);
            return static_cast<uint64_t>(vfs_symlink(target, linkpath));
        }
        case SYS_READLINK: {
            char path[512];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), path, 511) || arg3 == 0)
                return static_cast<uint64_t>(-EFAULT);
            if (!validate_user_ptr(reinterpret_cast<void *>(arg2), arg3, true))
                return static_cast<uint64_t>(-EFAULT);
            char target[512];
            const int result = vfs_readlink(path, target, arg3 < sizeof(target) ? arg3 : sizeof(target));
            if (result != 0)
                return static_cast<uint64_t>(result);
            const size_t length = kstring::strlen(target);
            STAC();
            const bool copied = safe_copy_to_user(reinterpret_cast<void *>(arg2), target, length + 1);
            CLAC();
            return copied ? static_cast<uint64_t>(length) : static_cast<uint64_t>(-EFAULT);
        }
        case SYS_GETVOLUMES: {
            if (arg2 > 16)
                arg2 = 16;
            if (arg1 == 0 || arg2 == 0)
                return 0;
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(VolumeInfo) * static_cast<size_t>(arg2),
                                   true))
                return static_cast<uint64_t>(-1);
            auto *volumes = static_cast<VolumeInfo *>(malloc(sizeof(VolumeInfo) * static_cast<size_t>(arg2)));
            if (!volumes)
                return static_cast<uint64_t>(-1);
            int count = volume_list(volumes, static_cast<int>(arg2));
            STAC();
            for (int i = 0; i < count; i++)
                reinterpret_cast<VolumeInfo *>(arg1)[i] = volumes[i];
            CLAC();
            free(volumes);
            return static_cast<uint64_t>(count);
        }
        case SYS_STORAGE_GET_MODE:
            return storage_get_mode();
        case SYS_STORAGE_SET_MODE: {
            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-1);
            uint64_t wm_pid = gui_get_wm_pid();
            if (wm_pid == 0 || p->pid != wm_pid)
                return static_cast<uint64_t>(-1);
            storage_set_mode(static_cast<uint32_t>(arg1));
            return 0;
        }
        case SYS_POLL:
            return static_cast<uint64_t>(
                sys_poll(reinterpret_cast<struct pollfd *>(arg1), static_cast<nfds_t>(arg2), static_cast<int>(arg3)));
        case SYS_SOCKET:
            return static_cast<uint64_t>(
                sockfd_create(static_cast<int>(arg1), static_cast<int>(arg2), static_cast<int>(arg3)));
        case SYS_BIND:
        case SYS_CONNECT: {
            SockAddrBuffer addr = {};
            const int64_t copied = copy_sockaddr_in(arg2, arg3, &addr);
            if (copied < 0)
                return static_cast<uint64_t>(copied);
            const auto *sa = reinterpret_cast<const struct sockaddr *>(addr.bytes);
            const int64_t r = syscall_num == SYS_BIND
                                  ? sockfd_bind(static_cast<int>(arg1), sa, static_cast<socklen_t>(copied))
                                  : sockfd_connect(static_cast<int>(arg1), sa, static_cast<socklen_t>(copied));
            return static_cast<uint64_t>(r);
        }
        case SYS_LISTEN:
            return static_cast<uint64_t>(sockfd_listen(static_cast<int>(arg1), static_cast<int>(arg2)));
        case SYS_ACCEPT:
        case SYS_GETSOCKNAME:
        case SYS_GETPEERNAME: {
            socklen_t room = 0;
            int64_t r = copy_socklen_in(arg3, &room);
            if (r < 0)
                return static_cast<uint64_t>(r);
            const socklen_t caller_room = room; // room becomes the address's size on the way out
            SockAddrBuffer addr = {};
            auto *sa = reinterpret_cast<struct sockaddr *>(addr.bytes);
            socklen_t *len_ptr = arg2 ? &room : nullptr;
            const int fd = static_cast<int>(arg1);
            if (syscall_num == SYS_ACCEPT) {
                r = sockfd_accept(fd, arg2 ? sa : nullptr, len_ptr, 0);
            } else if (syscall_num == SYS_GETSOCKNAME) {
                r = sockfd_getsockname(fd, sa, len_ptr);
            } else {
                r = sockfd_getpeername(fd, sa, len_ptr);
            }
            if (r < 0)
                return static_cast<uint64_t>(r);
            // accept answered a descriptor: the address is all that comes back.
            const int64_t result = r;
            r = arg2 ? copy_sockaddr_out(arg2, arg3, &addr, caller_room, room) : 0;
            return static_cast<uint64_t>(r < 0 ? r : result);
        }
        case SYS_SENDTO:
            return static_cast<uint64_t>(socket_sendto(static_cast<int>(arg1), arg2, arg3,
                                                       static_cast<int>(frame->arg4), frame->arg5, frame->arg6));
        case SYS_RECVFROM:
            return static_cast<uint64_t>(socket_recvfrom(static_cast<int>(arg1), arg2, arg3,
                                                         static_cast<int>(frame->arg4), frame->arg5, frame->arg6));
        case SYS_SENDMSG:
            return static_cast<uint64_t>(socket_sendmsg(static_cast<int>(arg1), arg2, static_cast<int>(arg3)));
        case SYS_RECVMSG:
            return static_cast<uint64_t>(socket_recvmsg(static_cast<int>(arg1), arg2, static_cast<int>(arg3)));
        case SYS_SHUTDOWN:
            return static_cast<uint64_t>(sockfd_shutdown(static_cast<int>(arg1), static_cast<int>(arg2)));
        case SYS_SETSOCKOPT: {
            SockAddrBuffer value = {}; // any option value is far smaller than an address
            const uint64_t len = frame->arg5;
            if (len > sizeof(value.bytes))
                return static_cast<uint64_t>(-EINVAL);
            if (len != 0) {
                if (!validate_user_ptr(reinterpret_cast<const void *>(frame->arg4), static_cast<size_t>(len), false))
                    return static_cast<uint64_t>(-EFAULT);
                STAC();
                const bool copied = safe_copy_from_user(value.bytes, reinterpret_cast<const void *>(frame->arg4),
                                                        static_cast<size_t>(len));
                CLAC();
                if (!copied)
                    return static_cast<uint64_t>(-EFAULT);
            }
            return static_cast<uint64_t>(sockfd_setsockopt(static_cast<int>(arg1), static_cast<int>(arg2),
                                                           static_cast<int>(arg3), value.bytes,
                                                           static_cast<socklen_t>(len)));
        }
        case SYS_GETSOCKOPT: {
            socklen_t len = 0;
            int64_t r = copy_socklen_in(frame->arg5, &len);
            if (r < 0)
                return static_cast<uint64_t>(r);
            uint8_t value[128] = {};
            r = sockfd_getsockopt(static_cast<int>(arg1), static_cast<int>(arg2), static_cast<int>(arg3), value, &len);
            if (r < 0)
                return static_cast<uint64_t>(r);
            if (!validate_user_ptr(reinterpret_cast<void *>(frame->arg4), len, true))
                return static_cast<uint64_t>(-EFAULT);
            STAC();
            bool ok = safe_copy_to_user(reinterpret_cast<void *>(frame->arg4), value, len);
            CLAC();
            if (frame->arg5) { // the option's real size, as value-result asks
                if (!validate_user_ptr(reinterpret_cast<void *>(frame->arg5), sizeof(len), true))
                    return static_cast<uint64_t>(-EFAULT);
                STAC();
                ok = safe_copy_to_user(reinterpret_cast<void *>(frame->arg5), &len, sizeof(len)) && ok;
                CLAC();
            }
            return static_cast<uint64_t>(ok ? 0 : -EFAULT);
        }
        case SYS_RESOLVE: {
            char hostname[DNS_MAX_NAME_LEN];
            if (!copy_string_from_user(reinterpret_cast<const char *>(arg1), hostname, DNS_MAX_NAME_LEN - 1))
                return static_cast<uint64_t>(-1);
            if (!validate_user_ptr(reinterpret_cast<void *>(arg2), sizeof(uint32_t), true))
                return static_cast<uint64_t>(-1);
            uint32_t ip = dns_resolve(hostname);
            if (ip == 0)
                return static_cast<uint64_t>(-1);
            STAC();
            *reinterpret_cast<uint32_t *>(arg2) = ip;
            CLAC();
            return 0;
        }
        case SYS_SHM_GET: {
            size_t size = 0;
            if (!round_up_page_size(arg1, &size))
                return static_cast<uint64_t>(-1);
            // Limit size to 16MB to fit within our fixed mapping slots
            if (size == 0 || size > 0x1000000)
                return static_cast<uint64_t>(-1);

            uint64_t sl_flags = spinlock_acquire_irqsave(&g_shm_lock);
            int id = -1;
            for (int i = 0; i < 64; i++) {
                if (!g_shm_blocks[i].used) {
                    id = i;
                    break;
                }
            }
            if (id == -1) {
                spinlock_release_irqrestore(&g_shm_lock, sl_flags);
                return static_cast<uint64_t>(-1);
            }

            size_t num_pages = size / 4096;
            void *phys_ptr = pmm_alloc_frames(num_pages);
            if (!phys_ptr) {
                spinlock_release_irqrestore(&g_shm_lock, sl_flags);
                return static_cast<uint64_t>(-1);
            }

            uint64_t phys_start = reinterpret_cast<uint64_t>(phys_ptr);
            kstring::zero_memory(reinterpret_cast<void *>(vmm_phys_to_virt(phys_start)), size);

            g_shm_blocks[id].phys_addr = phys_start;
            g_shm_blocks[id].size = size;
            g_shm_blocks[id].owner_pid = process_get_current() ? process_get_current()->pid : 0;
            g_shm_blocks[id].used = true;
            spinlock_release_irqrestore(&g_shm_lock, sl_flags);
            return static_cast<uint64_t>(id);
        }
        case SYS_SHM_MAP: {
            int id = (int)arg1;
            if (id < 0 || id >= 64)
                return static_cast<uint64_t>(-1);

            Process *p = process_get_current();
            if (!p)
                return static_cast<uint64_t>(-1);

            uint64_t sl_flags = spinlock_acquire_irqsave(&g_shm_lock);
            if (!g_shm_blocks[id].used) {
                spinlock_release_irqrestore(&g_shm_lock, sl_flags);
                return static_cast<uint64_t>(-1);
            }

            uint64_t phys_start = g_shm_blocks[id].phys_addr;
            size_t size = g_shm_blocks[id].size;
            spinlock_release_irqrestore(&g_shm_lock, sl_flags);

            // Fixed-offset mapping for SHM to avoid VMA list walking races
            uint64_t virt_start = shm_slot_address(id);

            uint64_t vma_flags = spinlock_acquire_irqsave(p->vma_lock_ptr);
            VMA *existing = vma_find(p->vmalist->head, virt_start);
            if (existing) {
                bool same_mapping = existing->start == virt_start && existing->end >= virt_start + size &&
                                    (existing->flags & PTE_SHARED);
                spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags);
                return same_mapping ? virt_start : static_cast<uint64_t>(-1);
            }

            // Publish the VMA and install the PTEs under one continuous lock
            // hold: munmap and fork's clone serialize on this same lock, so a
            // concurrent unmap can never clear (and steal) the frames of a
            // mapping whose metadata is not yet visible, and the clone can
            // never snapshot a half-installed region.
            uint64_t flags = PTE_PRESENT | PTE_USER | PTE_WRITABLE | PTE_SHARED;
            if (!vma_add(&p->vmalist->head, virt_start, virt_start + size, flags, VMAType::Shared)) {
                spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags);
                return static_cast<uint64_t>(-1);
            }

            uint64_t mapped = 0;
            for (; mapped < size; mapped += 4096) {
                pmm_refcount_inc(reinterpret_cast<void *>(phys_start + mapped));
                if (!vmm_map_page_in(p->page_table, virt_start + mapped, phys_start + mapped, flags).ok()) {
                    // The failed page's PTE was never written; its refcount
                    // bump is dropped below together with the mapped ones.
                    // Clear without flushing under the lock, then after the
                    // release ONE batched invalidate, the futex notify, and
                    // the refcount drops - never a shootdown or a frame
                    // release under vma_lock_ptr (finding C1).
                    for (uint64_t rollback = 0; rollback < mapped; rollback += 4096) {
                        vmm_unmap_page_no_flush(p->page_table, virt_start + rollback);
                    }
                    vma_remove(&p->vmalist->head, virt_start, virt_start + size);
                    spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags);
                    vmm_invalidate_tlb_range(virt_start, mapped / 4096);
                    for (uint64_t off = 0; off <= mapped; off += 4096) {
                        uint64_t shm_frame = phys_start + off;
                        futex_notify_freed_frames(&shm_frame, 1);
#ifdef DEBUG
                        g_mmap_debug_notify_frames++;
#endif
                        pmm_refcount_dec(reinterpret_cast<void *>(shm_frame));
                    }
                    return static_cast<uint64_t>(-1);
                }
            }
            spinlock_release_irqrestore(p->vma_lock_ptr, vma_flags);

            asm volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
            return virt_start;
        }
        case SYS_SHM_FREE: {
            Process *current = process_get_current();
            shm_unmap_from_process(current, (int)arg1);
            return shm_release_owner_reference(current, (int)arg1) ? 0 : static_cast<uint64_t>(-1);
        }
        case SYS_SHM_INFO: {
            int id = (int)arg1;
            if (id < 0 || id >= 64)
                return static_cast<uint64_t>(-1);
            uint64_t sl_flags = spinlock_acquire_irqsave(&g_shm_lock);
            uint64_t size = g_shm_blocks[id].used ? g_shm_blocks[id].size : (uint64_t)-1;
            spinlock_release_irqrestore(&g_shm_lock, sl_flags);
            return size;
        }
        case SYS_SHM_GET_OWNER: {
            int id = (int)arg1;
            if (id < 0 || id >= 64)
                return static_cast<uint64_t>(-1);
            uint64_t sl_flags = spinlock_acquire_irqsave(&g_shm_lock);
            uint32_t owner = g_shm_blocks[id].used ? g_shm_blocks[id].owner_pid : 0;
            spinlock_release_irqrestore(&g_shm_lock, sl_flags);
            return (uint64_t)owner;
        }
        case SYS_SHM_UNMAP:
            return shm_unmap_from_process(process_get_current(), (int)arg1) ? 0 : static_cast<uint64_t>(-1);
        case SYS_FUTEX:
            return sys_futex(reinterpret_cast<volatile uint32_t *>(arg1), static_cast<int>(arg2),
                             static_cast<uint32_t>(arg3), frame->arg4);
        case SYS_THREAD_CREATE:
            return sys_thread_create(reinterpret_cast<void (*)()>(arg1), reinterpret_cast<void *>(arg2),
                                     reinterpret_cast<void *>(arg3), frame, frame->arg5, frame->arg6, frame->arg4);
        case SYS_THREAD_EXIT:
            sys_thread_exit(static_cast<int64_t>(arg1));
            return 0; // unreachable: the thread never returns
        case SYS_THREAD_DETACH:
            return sys_thread_detach(arg1);
        case SYS_MPROTECT:
            return sys_mprotect(reinterpret_cast<void *>(arg1), static_cast<size_t>(arg2), static_cast<int>(arg3));
        case SYS_EPOLL_CREATE:
            return sys_epoll_create(static_cast<int>(arg1));
        case SYS_EPOLL_CTL:
            return sys_epoll_ctl(static_cast<int>(arg1), static_cast<int>(arg2), static_cast<int>(arg3),
                                 reinterpret_cast<struct epoll_event *>(frame->arg4));
        case SYS_EPOLL_WAIT:
            return sys_epoll_wait(static_cast<int>(arg1), reinterpret_cast<struct epoll_event *>(arg2),
                                  static_cast<int>(arg3), static_cast<int>(frame->arg4));
        case SYS_MEMFD_CREATE:
            return static_cast<uint64_t>(
                sys_memfd_create(reinterpret_cast<const char *>(arg1), static_cast<unsigned int>(arg2)));
        case SYS_FTRUNCATE:
            return static_cast<uint64_t>(sys_ftruncate(static_cast<int>(arg1), arg2));
        case SYS_SYNC:
            // Push every dirty cache page to disk; without this, dirty data
            // survives only until close/eviction and is lost on power cut.
            vfs_sync();
            return 0;
        case SYS_LSEEK:
            return static_cast<uint64_t>(
                sys_lseek(static_cast<int>(arg1), static_cast<int64_t>(arg2), static_cast<int>(arg3)));
        case SYS_SOUND_STREAM_OPEN: {
            if (!sound_is_initialized())
                return static_cast<uint64_t>(-19); // -ENODEV
            if (arg3 != 16 || (arg2 != 1 && arg2 != 2) || arg1 == 0 || arg1 > 192000)
                return static_cast<uint64_t>(-22); // -EINVAL
            return sound_stream_open(static_cast<uint32_t>(arg1), static_cast<uint32_t>(arg2),
                                     static_cast<uint32_t>(arg3))
                       ? 0
                       : static_cast<uint64_t>(-12); // -ENOMEM: stream ring unavailable
        }
        case SYS_SOUND_STREAM_END:
            sound_stream_end();
            return 0;
        case SYS_SOUND_STOP:
            sound_stream_stop();
            return 0;
        case SYS_SOUND_PAUSE: {
            if (!sound_is_initialized() || !sound_stream_active())
                return static_cast<uint64_t>(-22); // -EINVAL
            sound_stream_pause();
            return 0;
        }
        case SYS_SOUND_RESUME: {
            if (!sound_is_initialized() || !sound_stream_active())
                return static_cast<uint64_t>(-22); // -EINVAL
            sound_stream_resume();
            return 0;
        }
        case SYS_SOUND_STATUS: {
            if (!validate_user_ptr(reinterpret_cast<void *>(arg1), sizeof(sound_status), true))
                return static_cast<uint64_t>(-14); // -EFAULT
            sound_status st = {};
            if (!sound_stream_status(&st))
                return static_cast<uint64_t>(-22); // -EINVAL
            STAC();
            *reinterpret_cast<sound_status *>(arg1) = st;
            CLAC();
            return 0;
        }
        case SYS_SOUND_VOLUME: {
            if (!sound_is_initialized())
                return static_cast<uint64_t>(-19); // -ENODEV
            if (arg1 > SOUND_VOLUME_MAX)
                return static_cast<uint64_t>(-22); // -EINVAL
            sound_set_volume(static_cast<uint8_t>(arg1));
            return 0;
        }
        case SYS_INPUT_ENUM_DEVICES: {
            size_t max_count = (size_t)arg2;
            size_t bytes = 0;
            if (!checked_mul_size(max_count, sizeof(InputDeviceInfo), &bytes))
                return static_cast<uint64_t>(-22); // -EINVAL
            if (max_count != 0 && !validate_user_ptr(reinterpret_cast<void *>(arg1), bytes, true))
                return static_cast<uint64_t>(-14); // -EFAULT
            InputDeviceInfo infos[INPUT_MAX_DEVICES];
            size_t count = input_enum_devices(infos, INPUT_MAX_DEVICES);
            if (max_count != 0 && count != 0) {
                size_t copy = count > max_count ? max_count : count;
                STAC();
                kstring::memcpy(reinterpret_cast<void *>(arg1), infos, copy * sizeof(InputDeviceInfo));
                CLAC();
            }
            return static_cast<uint64_t>(count);
        }
        case SYS_INPUT_SET_POINTER_SPEED:
            if (!syscall_caller_is_root())
                return static_cast<uint64_t>(-EPERM);
            input_set_pointer_speed(static_cast<uint32_t>(arg1));
            return 0;
        case SYS_INPUT_SET_REPEAT_RATE:
            if (!syscall_caller_is_root())
                return static_cast<uint64_t>(-EPERM);
            input_set_repeat_rate(static_cast<uint32_t>(arg1), static_cast<uint32_t>(arg2));
            return 0;
        case SYS_INPUT_SET_DEVICE_ENABLED: {
            if (!syscall_caller_is_root())
                return static_cast<uint64_t>(-EPERM);
            uint32_t id = static_cast<uint32_t>(arg1);
            if (!input_is_valid_device_id(id))
                return static_cast<uint64_t>(-22); // -EINVAL
            input_set_device_enabled(id, arg2 != 0);
            return 0;
        }
        case SYS_NET_STATUS:
            return static_cast<uint64_t>(sys_net_status(reinterpret_cast<NetStatus *>(arg1)));
        case SYS_PING:
            return static_cast<uint64_t>(
                sys_ping(static_cast<uint32_t>(arg1), static_cast<uint32_t>(arg2), reinterpret_cast<uint32_t *>(arg3)));
        case SYS_NET_RENEW:
            if (!syscall_caller_is_root())
                return static_cast<uint64_t>(-EPERM);
            return static_cast<uint64_t>(sys_net_renew());
        case SYS_SET_TIME: {
            if (!syscall_caller_is_root())
                return static_cast<uint64_t>(-EPERM);
            // NTP discipline: UTC epoch seconds, accepted range 2000..2100.
            if (arg1 < 946684800ULL || arg1 >= 4102444800ULL)
                return static_cast<uint64_t>(-22); // -EINVAL
            wallclock_set_utc_epoch(arg1);
            return 0;
        }
        case SYS_SET_TIMEZONE: {
            if (!syscall_caller_is_root())
                return static_cast<uint64_t>(-EPERM);
            const int32_t minutes = static_cast<int32_t>(arg1);
            if (minutes < -14 * 60 || minutes > 14 * 60)
                return static_cast<uint64_t>(-22); // -EINVAL
            wallclock_set_tz_offset(minutes * 60);
            return 0;
        }
        case SYS_GET_UTC_EPOCH:
            return wallclock_utc_epoch();
        default:
            KLOG(LogModule::Kernel, LogLevel::Warn, "unknown syscall: %d", syscall_num);
            return static_cast<uint64_t>(-ENOSYS);
    }
}
