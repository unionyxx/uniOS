#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vmm.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/sync/futex.h>
#include <kernel/syscall.h>
#include <libk/kstring.h>
#include <uapi/syscalls_ext.h>

static void fd_dummy_thread_entry()
{
    while (true) {
        scheduler_yield();
    }
}

// A descriptor table with one live entry (slot 3) over a vnode-less file.
static File *table_with_entry(FdTable **table_out)
{
    FdTable *t = fd_table_alloc(false);
    if (!t)
        return nullptr;
    File *file = file_create(nullptr, O_RDONLY);
    if (!file) {
        fd_table_release(t);
        return nullptr;
    }
    t->fds[3].file = file;
    file_ref(file); // the slot's reference
    *table_out = t;
    return file;
}

KTEST(fd_table_fork_shares_open_files)
{
    FdTable *parent = nullptr;
    File *file = table_with_entry(&parent);
    KTEST_EXPECT(parent != nullptr && file != nullptr);
    if (!parent || !file)
        return;
    KTEST_EXPECT_EQ(file->refs, 2u); // ours + the parent's slot

    FdTable *child = fd_table_copy(parent);
    KTEST_EXPECT(child != nullptr);
    if (!child) {
        fd_table_release(parent);
        file_release(file);
        return;
    }
    KTEST_EXPECT(child != parent);
    // Fork inherits the same open file (one shared position), not a copy.
    KTEST_EXPECT(child->fds[3].file == file);
    KTEST_EXPECT_EQ(file->refs, 3u);

    child->fds[3].file = nullptr; // child closes its view
    file_release(file);
    KTEST_EXPECT(parent->fds[3].file == file);
    KTEST_EXPECT_EQ(file->refs, 2u);

    fd_table_release(child);
    fd_table_release(parent);
    file_release(file); // the table releases dropped the slot references
}

KTEST(fd_table_thread_shares_live)
{
    FdTable *leader = fd_table_alloc(false);
    File *file = file_create(nullptr, O_RDONLY);
    KTEST_EXPECT(leader != nullptr && file != nullptr);
    if (!leader || !file) {
        if (leader)
            fd_table_release(leader);
        return;
    }
    FdTable *thread_view = fd_table_share(leader);
    KTEST_EXPECT(thread_view == leader);
    leader->fds[3].file = file; // mutation through one pointer
    file_ref(file);             // is visible through the other
    KTEST_EXPECT(thread_view->fds[3].file == file);
    KTEST_EXPECT_EQ(leader->refs, 2u);

    fd_table_release(leader); // leader dies, thread keeps the table
    KTEST_EXPECT_EQ(thread_view->refs, 1u);
    fd_table_release(thread_view);
    file_release(file);
}

KTEST(fd_table_alloc_marks_stdio_slots)
{
    // Every new process starts with stdin, stdout and stderr open on the
    // console: three separate open files over one device.
    FdTable *t = fd_table_alloc();
    KTEST_EXPECT(t != nullptr);
    if (!t)
        return;
    KTEST_EXPECT(t->fds[0].file != nullptr);
    KTEST_EXPECT(t->fds[1].file != nullptr);
    KTEST_EXPECT(t->fds[2].file != nullptr);
    KTEST_EXPECT(t->fds[3].file == nullptr);
    KTEST_EXPECT_EQ(t->refs, 1u);
    if (t->fds[0].file && t->fds[1].file && t->fds[2].file) {
        KTEST_EXPECT(t->fds[0].file != t->fds[1].file);
        KTEST_EXPECT(t->fds[0].file->vnode == t->fds[1].file->vnode);
        KTEST_EXPECT((t->fds[0].file->flags & O_ACCMODE) == O_RDONLY);
        KTEST_EXPECT((t->fds[1].file->flags & O_ACCMODE) == O_WRONLY);
        KTEST_EXPECT(S_ISCHR(t->fds[0].file->vnode->mode));
    }
    fd_table_release(t);

    FdTable *bare = fd_table_alloc(false);
    KTEST_EXPECT(bare != nullptr);
    if (!bare)
        return;
    KTEST_EXPECT(bare->fds[0].file == nullptr);
    fd_table_release(bare);
}

KTEST(fd_table_thread_create_shares_parent_table)
{
    Process *parent = process_get_current();
    KTEST_EXPECT(parent != nullptr);

    uint64_t *orig_page_table = parent->page_table;
    if (!parent->page_table)
        parent->page_table = vmm_get_kernel_pml4();

    SyscallFrame mock_frame = {};
    mock_frame.cs = 0x08;
    mock_frame.ss = 0x10;
    mock_frame.rflags = 0x202;

    void *stack = malloc(4096);
    KTEST_EXPECT(stack != nullptr);
    void *stack_top = reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(stack) + 4096);

    int64_t tid = sys_thread_create(fd_dummy_thread_entry, nullptr, stack_top, &mock_frame);
    KTEST_EXPECT(tid > 0);

    Process *thread = process_find_by_pid(static_cast<uint64_t>(tid));
    KTEST_EXPECT(thread != nullptr);
    if (thread) {
        // Live sharing, not a copy: same table object, refcount bumped.
        KTEST_EXPECT(thread->fdtab == parent->fdtab);
        KTEST_EXPECT_EQ(parent->fdtab->refs, 2u);
    }

    // Reap the throwaway thread (futex-ktest pattern: it never ran
    // process_exit; the reaper releases its fd-table reference by itself).
    // IRQs off across the zombify + reap: the tick-driven kernel-zombie
    // reaper steals unwaited pid-0 zombies, so without this guard a timer
    // IRQ between the Zombie store and waitpid frees the child first and
    // the sever writes below land in freed memory.
    const uint64_t reap_flags = interrupts_save_disable();
    if (thread) {
        scheduler_remove_from_ready_queue(thread);
        thread->state = ProcessState_Zombie;
        // The thread never exits through SYS_THREAD_EXIT: drain its TLS
        // mapping by hand, then sever its references (not the shared list
        // itself) so the reaper cannot follow them.
        if (thread->tls_lo != 0) {
            (void)munmap_process_range(thread, thread->tls_lo, thread->tls_len);
            thread->tls_lo = 0;
            thread->tls_len = 0;
        }
        thread->vmalist = nullptr;
        thread->page_table = nullptr;
    }
    int32_t status = 0;
    const int64_t reaped = process_waitpid(tid, &status, 0);
    interrupts_restore(reap_flags);
    KTEST_EXPECT_EQ(reaped, tid);

    free(stack);
    parent->page_table = orig_page_table;
}
