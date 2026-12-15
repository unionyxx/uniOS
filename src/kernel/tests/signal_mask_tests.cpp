#include <kernel/ktest.h>
#include <kernel/mm/vma.h>
#include <kernel/mm/vmm.h>
#include <kernel/process.h>
#include <kernel/signal.h>
#include <kernel/syscall.h>
#include <kernel/user_ptr.h>
#include <libk/kstring.h>
#include <sys/mman.h>
#include <uapi/errno.h>
#include <uapi/syscalls.h>

#define MASK_CHECK(cond)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            ktest_record_failure(#cond, __FILE__, __LINE__);                                                           \
            goto cleanup;                                                                                              \
        }                                                                                                              \
    } while (0)
#define MASK_CHECK_EQ(a, b) MASK_CHECK((a) == (b))
#define KERNEL_BIT(sig) (1ULL << (sig))
#define USER_BIT(sig) (1ULL << ((sig) - 1))

KTEST(signal_masks_and_tgkill)
{
    Process *p = process_get_current();
    KTEST_EXPECT(p != nullptr);

    uint64_t *orig_page_table = p->page_table;
    VMA *orig_vma_list = p->vmalist->head;
    const SignalControl orig_signals = p->signals;
    uint64_t mapping = static_cast<uint64_t>(-1);
    SyscallFrame mmap_frame = {};
    mmap_frame.arg4 = MAP_PRIVATE | MAP_ANONYMOUS;
    mmap_frame.arg5 = static_cast<uint64_t>(-1);

    if (!p->page_table)
        p->page_table = vmm_get_kernel_pml4();
    mapping = syscall_handler(SYS_MMAP, 0, 4096, PROT_READ | PROT_WRITE, &mmap_frame);
    MASK_CHECK(static_cast<int64_t>(mapping) > 0);
    {
        const uint64_t set_addr = mapping;
        const uint64_t old_addr = mapping + 16;
        const auto put = [](uint64_t addr, sigset_t value) {
            KSTAC();
            kstring::memcpy(reinterpret_cast<void *>(addr), &value, sizeof(value));
            KCLAC();
        };
        const auto get = [](uint64_t addr) {
            sigset_t value = 0;
            KSTAC();
            kstring::memcpy(&value, reinterpret_cast<const void *>(addr), sizeof(value));
            KCLAC();
            return value;
        };

        SyscallFrame frame = {};
        frame.arg4 = sizeof(sigset_t);
        p->signals.pending = 0;
        p->signals.blocked = KERNEL_BIT(SIGTERM);

        put(set_addr, USER_BIT(SIGUSR1) | USER_BIT(SIGKILL) | USER_BIT(SIGSTOP) | (1ULL << 63));
        MASK_CHECK_EQ(syscall_handler(SYS_SIGPROCMASK, SIG_BLOCK, set_addr, old_addr, &frame), 0ULL);
        MASK_CHECK_EQ(get(old_addr), USER_BIT(SIGTERM));
        MASK_CHECK_EQ(p->signals.blocked, KERNEL_BIT(SIGTERM) | KERNEL_BIT(SIGUSR1));

        // Pending includes blocked signals and uses the userspace bit layout.
        p->signals.pending = KERNEL_BIT(SIGTERM) | KERNEL_BIT(SIGUSR1);
        MASK_CHECK_EQ(syscall_handler(SYS_SIGPENDING, old_addr, sizeof(sigset_t), 0, &frame), 0ULL);
        MASK_CHECK_EQ(get(old_addr), USER_BIT(SIGTERM) | USER_BIT(SIGUSR1));

        MASK_CHECK_EQ(
            sys_rt_sigprocmask(SIG_UNBLOCK, reinterpret_cast<const sigset_t *>(set_addr), nullptr, sizeof(sigset_t)),
            0);
        MASK_CHECK_EQ(p->signals.blocked, KERNEL_BIT(SIGTERM));
        MASK_CHECK_EQ(p->signals.pending, KERNEL_BIT(SIGTERM) | KERNEL_BIT(SIGUSR1));

        // A null set only queries, so even an unknown `how` is ignored.
        MASK_CHECK_EQ(sys_rt_sigprocmask(99, nullptr, reinterpret_cast<sigset_t *>(old_addr), sizeof(sigset_t)), 0);
        MASK_CHECK_EQ(get(old_addr), USER_BIT(SIGTERM));
        MASK_CHECK_EQ(sys_rt_sigprocmask(99, reinterpret_cast<const sigset_t *>(set_addr), nullptr, sizeof(sigset_t)),
                      -EINVAL);
        MASK_CHECK_EQ(p->signals.blocked, KERNEL_BIT(SIGTERM));

        // Input is read before oldset is written, so the two may alias.
        put(set_addr, USER_BIT(SIGUSR2));
        MASK_CHECK_EQ(sys_rt_sigprocmask(SIG_SETMASK, reinterpret_cast<const sigset_t *>(set_addr),
                                         reinterpret_cast<sigset_t *>(set_addr), sizeof(sigset_t)),
                      0);
        MASK_CHECK_EQ(get(set_addr), USER_BIT(SIGTERM));
        MASK_CHECK_EQ(p->signals.blocked, KERNEL_BIT(SIGUSR2));

        // Invalid identifiers and signals are refused before any lookup.
        // Successful delivery and SI_TKILL are exercised by a real userspace
        // thread; this ktest runs as kernel TGID 0, which tgkill must refuse.
        p->signals.pending = 0;
        MASK_CHECK_EQ(sys_tgkill(0, p->pid, SIGUSR1), -EINVAL);
        MASK_CHECK_EQ(sys_tgkill(1, 0, SIGUSR1), -EINVAL);
        MASK_CHECK_EQ(sys_tgkill(1, 1000000, SIGUSR1), -ESRCH);
        MASK_CHECK_EQ(sys_tgkill(1, 1, NSIG), -EINVAL);
        MASK_CHECK_EQ(p->signals.pending, 0ULL);

        const sigset_t not_user = 0;
        MASK_CHECK_EQ(sys_rt_sigprocmask(SIG_BLOCK, &not_user, nullptr, sizeof(sigset_t)), -EFAULT);
        MASK_CHECK_EQ(sys_rt_sigprocmask(SIG_BLOCK, nullptr, nullptr, sizeof(sigset_t) + 1), -EINVAL);
        MASK_CHECK_EQ(sys_rt_sigpending(nullptr, sizeof(sigset_t)), -EFAULT);
        MASK_CHECK_EQ(sys_rt_sigpending(reinterpret_cast<sigset_t *>(old_addr), sizeof(sigset_t) + 1), -EINVAL);
    }

cleanup:
    if (static_cast<int64_t>(mapping) > 0)
        (void)syscall_handler(SYS_MUNMAP, mapping, 4096, 0, &mmap_frame);
    p->signals = orig_signals;
    p->page_table = orig_page_table;
    p->vmalist->head = orig_vma_list;
}

#undef KERNEL_BIT
#undef USER_BIT
#undef MASK_CHECK_EQ
#undef MASK_CHECK
