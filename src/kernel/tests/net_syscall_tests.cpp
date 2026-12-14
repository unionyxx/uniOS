#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vma.h>
#include <kernel/mm/vmm.h>
#include <kernel/net/net.h>
#include <kernel/net/sockfd.h>
#include <kernel/net/tcp.h>
#include <kernel/process.h>
#include <kernel/syscall.h>
#include <kernel/user_ptr.h>
#include <libk/kstring.h>
#include <uapi/errno.h>
#include <uapi/syscalls_ext.h>

namespace {

constexpr uint64_t TEST_VADDR = 0x10000000ULL;

} // namespace

KTEST(net_syscall_status_rejects_kernel_pointer)
{
    NetStatus local = {};
    int64_t res = sys_net_status(&local);
    KTEST_EXPECT_EQ(res, -14); // -EFAULT: kernel-space pointer rejected
}

KTEST(net_syscall_status_fills_struct)
{
    Process *current = process_get_current();
    KTEST_EXPECT(current != nullptr);

    uint64_t *orig_page_table = current->page_table;
    VMA *orig_vma_list = current->vmalist->head;

    if (!current->page_table)
        current->page_table = vmm_get_kernel_pml4();

    // sys_net_status validates the out pointer as a user address: map a
    // real user page and install its VMA (futex-test pattern).
    void *page = pmm_alloc_frame();
    KTEST_EXPECT(page != nullptr);
    Result<void> map = vmm_replace_page_in(current->page_table, TEST_VADDR, reinterpret_cast<uint64_t>(page),
                                           PTE_PRESENT | PTE_USER | PTE_WRITABLE);
    KTEST_EXPECT(map.ok());

    VMA *vma = static_cast<VMA *>(malloc(sizeof(VMA)));
    KTEST_EXPECT(vma != nullptr);
    vma->start = TEST_VADDR;
    vma->end = TEST_VADDR + 4096;
    vma->flags = PTE_PRESENT | PTE_USER | PTE_WRITABLE;
    vma->type = VMAType::Anonymous;
    vma->next = nullptr;
    current->vmalist->head = vma;

    NetStatus *out = reinterpret_cast<NetStatus *>(TEST_VADDR);
    KSTAC();
    kstring::zero_memory(out, sizeof(NetStatus));
    KCLAC();
    int64_t res = sys_net_status(out);
    KTEST_EXPECT_EQ(res, 0);
    NetStatus status;
    KSTAC();
    status = *out;
    KCLAC();
    // ktest context: deferred services (net_init) have not run yet.
    KTEST_EXPECT_EQ(status.nic, static_cast<uint8_t>(NET_NIC_NONE));
    KTEST_EXPECT_EQ(status.link_up, 0);
    KTEST_EXPECT_EQ(status.configured, 0);
    KTEST_EXPECT_EQ(status.ip, 0u);
    KTEST_EXPECT_EQ(status.gateway, 0u);

    vmm_unmap_page_in(current->page_table, TEST_VADDR);
    pmm_free_frame(page);
    free(vma);

    current->page_table = orig_page_table;
    current->vmalist->head = orig_vma_list;
}

// A socket is a descriptor: socket calls on any other descriptor answer
// ENOTSOCK, on a closed one EBADF, and closing the descriptor gives the
// stack's slot back.
KTEST(net_socket_is_a_descriptor)
{
    struct sockaddr_in any = {};
    any.sin_family = AF_INET;
    auto *any_addr = reinterpret_cast<struct sockaddr *>(&any);

    size_t slots_in_use = 0;
    for (int i = 0; i < TCP_MAX_SOCKETS; i++)
        slots_in_use += tcp_slot_in_use(i) ? 1 : 0;

    KTEST_EXPECT_EQ(sockfd_bind(0, any_addr, sizeof(any)), -ENOTSOCK); // fd 0 is the console
    KTEST_EXPECT_EQ(sockfd_listen(0, 1), -ENOTSOCK);
    KTEST_EXPECT_EQ(sockfd_recvfrom(9999, nullptr, 0, 0, nullptr, nullptr), -EBADF);
    KTEST_EXPECT_EQ(sockfd_create(AF_INET6, SOCK_STREAM, 0), -EAFNOSUPPORT);
    KTEST_EXPECT_EQ(sockfd_create(AF_INET, SOCK_RAW, 0), -ESOCKTNOSUPPORT);
    KTEST_EXPECT_EQ(sockfd_create(AF_INET, SOCK_STREAM, IPPROTO_UDP), -EPROTONOSUPPORT);

    const int64_t fd = sockfd_create(AF_INET, SOCK_STREAM, 0);
    KTEST_EXPECT(fd >= 3);
    if (fd < 0)
        return;
    KTEST_EXPECT_EQ(sockfd_listen(static_cast<int>(fd), 4), -EINVAL);                   // not bound
    KTEST_EXPECT_EQ(sockfd_accept(static_cast<int>(fd), nullptr, nullptr, 0), -EINVAL); // not listening
    KTEST_EXPECT_EQ(sockfd_bind(static_cast<int>(fd), any_addr, sizeof(any) - 1), -EINVAL);
    KTEST_EXPECT_EQ(sockfd_bind(static_cast<int>(fd), any_addr, sizeof(any)), 0);
    int type = 0;
    socklen_t len = sizeof(type);
    KTEST_EXPECT_EQ(sockfd_getsockopt(static_cast<int>(fd), SOL_SOCKET, SO_TYPE, &type, &len), 0);
    KTEST_EXPECT_EQ(type, SOCK_STREAM);
    KTEST_EXPECT_EQ(len, static_cast<socklen_t>(sizeof(type)));

    KTEST_EXPECT_EQ(vfs_close(static_cast<int>(fd)), 0);
    KTEST_EXPECT_EQ(sockfd_listen(static_cast<int>(fd), 4), -EBADF); // closed

    size_t after = 0;
    for (int i = 0; i < TCP_MAX_SOCKETS; i++)
        after += tcp_slot_in_use(i) ? 1 : 0;
    KTEST_EXPECT_EQ(after, slots_in_use);
}

KTEST(net_syscall_renew_gated_before_init)
{
    // ktest context: deferred services (net_init) have not run yet.
    KTEST_EXPECT_EQ(sys_net_renew(), static_cast<int64_t>(-11)); // -EAGAIN
}

KTEST(net_renew_guard_rejects_double_entry)
{
    KTEST_EXPECT(net_renew_begin());
    KTEST_EXPECT(!net_renew_begin()); // second entry while in flight
    net_renew_end();
    KTEST_EXPECT(net_renew_begin()); // guard released, entry works again
    net_renew_end();
}

KTEST(net_renew_guard_visible_to_dhcp_tick)
{
    // dhcp_tick() (called from net_poll()) must be able to see the renew
    // guard so it does not drive its own T1 renewal while a manual renew
    // exchange is mid-flight. The gate itself is only live with a bound
    // lease, which ktest context never has; this pins the observable half.
    KTEST_EXPECT(!net_renew_in_progress());
    KTEST_EXPECT(net_renew_begin());
    KTEST_EXPECT(net_renew_in_progress());
    net_renew_end();
    KTEST_EXPECT(!net_renew_in_progress());
}
