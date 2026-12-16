#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vma.h>
#include <kernel/mm/vmm.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/sync/futex.h>
#include <libk/kstring.h>
#include <uapi/errno.h>
#include <uapi/signal.h>
#include <uapi/syscalls.h>

namespace {

constexpr uint64_t k_user_page = 4096;
constexpr uint64_t k_test_vaddr = 0x10000000ULL;
volatile uint32_t *g_park_word = nullptr;

// A forked child parks here in a signal-aware futex wait until a signal
// (the group kill below) breaks the wait; a fatal one makes it exit.
void fork_child_park()
{
    sys_futex(g_park_word, FUTEX_WAIT, 0);
    while (true) {
        if (scheduler_fatal_signal_pending(process_get_current()))
            process_exit(0);
        scheduler_yield();
    }
}

bool wait_until_gone(uint64_t pid)
{
    for (int i = 0; i < 500; i++) {
        if (process_find_by_pid(pid) == nullptr)
            return true;
        scheduler_yield();
    }
    return process_find_by_pid(pid) == nullptr;
}

bool wait_until_parked(uint64_t pid)
{
    for (int i = 0; i < 200; i++) {
        Process *c = process_find_by_pid(pid);
        if (c && (c->state == ProcessState_Blocked || c->state == ProcessState_Waiting))
            return true;
        scheduler_yield();
    }
    return false;
}

} // namespace

// The kernel task answers for itself: its ids, the refusals no process can
// avoid, and the kill selectors against pids and groups that do not exist.
KTEST(process_group_self)
{
    Process *self = process_get_current();
    KTEST_EXPECT(self != nullptr);

    KTEST_EXPECT_EQ(process_getpgid(0), static_cast<int64_t>(self->pgid));
    KTEST_EXPECT_EQ(process_getsid(0), static_cast<int64_t>(self->sid));
    KTEST_EXPECT_EQ(process_getpgid(999999), -ESRCH);
    KTEST_EXPECT_EQ(process_getsid(999999), -ESRCH);

    KTEST_EXPECT_EQ(process_setpgid(0, 0), 0); // own group: no change
    KTEST_EXPECT_EQ(process_setpgid(999999, 0), -ESRCH);
    KTEST_EXPECT_EQ(process_setpgid(0, 999999), -EPERM); // no such group

    // The task leads its own group, so it cannot start a session.
    KTEST_EXPECT_EQ(process_setsid(), -EPERM);

    KTEST_EXPECT_EQ(sys_kill(999999, 0), -ESRCH);
    KTEST_EXPECT_EQ(sys_kill(-999999, 0), -ESRCH); // no process in that group
    KTEST_EXPECT_EQ(sys_kill(1, 40), -EINVAL);
    // The kernel task is outside every signalable group: its own (pid 0)
    // included, and "every process" never means the kernel itself.
    KTEST_EXPECT_EQ(sys_kill(0, 0), -ESRCH);
    KTEST_EXPECT_EQ(sys_kill(0, 999999), -EINVAL);
}

// A forked child inherits the group and session; its parent may move it
// into another group of the same session until it execs; a signal to a
// group reaches every member.
KTEST(process_group_fork_and_kill)
{
    Process *leader = process_get_current();
    KTEST_EXPECT(leader != nullptr);
    if (!leader)
        return;

    const uint64_t *orig_page_table = leader->page_table;
    VMA *orig_vma_list = leader->vmalist->head;

    // A private throwaway address space: the kernel pml4 is not clonable.
    uint64_t *throwaway_pml4 = vmm_create_address_space();
    KTEST_EXPECT(throwaway_pml4 != nullptr);
    if (!throwaway_pml4)
        return;
    leader->page_table = throwaway_pml4;

    // The park word's page, and one kernel stack page per child: two
    // children run at once here, so they cannot share a stack.
    void *page = pmm_alloc_frame();
    void *stack_page[2] = {pmm_alloc_frame(), pmm_alloc_frame()};
    KTEST_EXPECT(page != nullptr && stack_page[0] != nullptr && stack_page[1] != nullptr);
    if (!page || !stack_page[0] || !stack_page[1]) {
        pmm_free_frame(page);
        pmm_free_frame(stack_page[0]);
        pmm_free_frame(stack_page[1]);
        vmm_free_address_space(throwaway_pml4);
        leader->page_table = const_cast<uint64_t *>(orig_page_table);
        return;
    }
    auto *page_alias = reinterpret_cast<uint8_t *>(vmm_phys_to_virt(reinterpret_cast<uint64_t>(page)));
    KTEST_EXPECT(vmm_replace_page_in(throwaway_pml4, k_test_vaddr, reinterpret_cast<uint64_t>(page),
                                     PTE_PRESENT | PTE_USER | PTE_WRITABLE)
                     .ok());
    *reinterpret_cast<volatile uint32_t *>(page_alias) = 0;
    g_park_word = reinterpret_cast<volatile uint32_t *>(k_test_vaddr);

    VMA *vma = static_cast<VMA *>(malloc(sizeof(VMA)));
    KTEST_EXPECT(vma != nullptr);
    if (!vma) {
        pmm_free_frame(page);
        pmm_free_frame(stack_page[0]);
        pmm_free_frame(stack_page[1]);
        vmm_free_address_space(throwaway_pml4);
        leader->page_table = const_cast<uint64_t *>(orig_page_table);
        return;
    }
    vma->start = k_test_vaddr;
    vma->end = k_test_vaddr + k_user_page;
    vma->flags = PTE_PRESENT | PTE_USER | PTE_WRITABLE;
    vma->type = VMAType::Anonymous;
    vma->next = nullptr;
    leader->vmalist->head = vma;

    SyscallFrame fork_frame = {};
    fork_frame.rip = reinterpret_cast<uint64_t>(fork_child_park);
    fork_frame.cs = 0x08;
    fork_frame.ss = 0x10;
    fork_frame.rflags = 0x202;

    uint64_t children[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        fork_frame.rsp = vmm_phys_to_virt(reinterpret_cast<uint64_t>(stack_page[i])) + k_user_page;
        children[i] = process_fork(&fork_frame);
        KTEST_EXPECT(children[i] > 0 && children[i] < static_cast<uint64_t>(-4096));
        if (children[i] > 0 && children[i] < static_cast<uint64_t>(-4096))
            KTEST_EXPECT(wait_until_parked(children[i]));
    }

    // Inherited ids, then the parent moves the first child into a group
    // of its own (pgid 0 names the target), and the second one joins it.
    if (children[0]) {
        KTEST_EXPECT_EQ(process_getpgid(children[0]), static_cast<int64_t>(leader->pgid));
        Process *first = process_find_by_pid(children[0]);
        KTEST_EXPECT(first != nullptr);
        KTEST_EXPECT(first && first->sid == leader->sid && !first->execed);
        KTEST_EXPECT_EQ(process_setpgid(children[0], 0), 0);
        KTEST_EXPECT_EQ(process_getpgid(children[0]), static_cast<int64_t>(children[0]));
    }
    if (children[1]) {
        KTEST_EXPECT_EQ(process_setpgid(children[1], children[0]), 0);
        KTEST_EXPECT_EQ(process_getpgid(children[1]), static_cast<int64_t>(children[0]));
    }

    // The rules, each restored right after it is exercised.
    Process *first = children[0] ? process_find_by_pid(children[0]) : nullptr;
    if (first) {
        const uint64_t parent_pid = first->parent_pid;
        first->parent_pid = 1234; // somebody else's child
        KTEST_EXPECT_EQ(process_setpgid(children[0], children[0]), -ESRCH);
        first->parent_pid = parent_pid;

        first->execed = true; // it has run exec: its group is its own business now
        KTEST_EXPECT_EQ(process_setpgid(children[0], children[0]), -EACCES);
        first->execed = false;

        const uint64_t sid = first->sid;
        first->sid = first->leader_pid; // a session leader cannot move groups
        KTEST_EXPECT_EQ(process_setpgid(children[0], children[0]), -EPERM);
        first->sid = sid;

        first->sid = leader->sid + 1; // another session
        KTEST_EXPECT_EQ(process_setpgid(children[0], children[0]), -EPERM);
        first->sid = sid;

        KTEST_EXPECT_EQ(process_setpgid(children[0], 999999), -EPERM); // no such group

        // Signalling is per user id: another user's process is refused,
        // while the caller's own group always includes the caller.
        leader->uid = 3;
        first->uid = 5;
        KTEST_EXPECT_EQ(sys_kill(static_cast<int64_t>(children[0]), 0), -EPERM);
        KTEST_EXPECT_EQ(sys_kill(-static_cast<int64_t>(children[0]), 0), -EPERM);
        leader->uid = 0;
        first->uid = 0;
    }

    // One signal to the group ends both members; the group is then empty.
    KTEST_EXPECT_EQ(sys_kill(-static_cast<int64_t>(children[0]), SIGKILL), 0);
    for (int i = 0; i < 2; i++) {
        if (children[i])
            KTEST_EXPECT(wait_until_gone(children[i]));
    }
    KTEST_EXPECT_EQ(sys_kill(-static_cast<int64_t>(children[0]), 0), -ESRCH);

    g_park_word = nullptr;
    leader->page_table = const_cast<uint64_t *>(orig_page_table);
    leader->vmalist->head = orig_vma_list;

    // Leave the throwaway page tables before freeing them: the context
    // switches above loaded them into CR3, and the pml4 frame must not go
    // back to the PMM under a live CR3.
    vmm_switch_address_space(
        reinterpret_cast<uint64_t *>(reinterpret_cast<uint64_t>(vmm_get_kernel_pml4()) - vmm_get_hhdm_offset()));
    vmm_unmap_page_in(throwaway_pml4, k_test_vaddr);
    vmm_free_address_space(throwaway_pml4);
    pmm_free_frame(page);
    pmm_free_frame(stack_page[0]);
    pmm_free_frame(stack_page[1]);
    free(vma);
    leader->signals.pending = 0;
}
