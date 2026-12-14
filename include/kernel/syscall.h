#pragma once
#include <stddef.h>
#include <stdint.h>
#include <uapi/fcntl.h>
#include <uapi/fs.h>
#include <uapi/stat.h>
#include <uapi/syscalls.h>

constexpr int MAX_OPEN_FILES = 128;

struct VNode;
struct Process;
struct VfsDirent;

// Open file description: every descriptor that refers to the same open
// (dup, fork inheritance, SCM_RIGHTS) shares this object and its position.
struct File
{
    VNode *vnode;
    uint64_t offset;  // position for read/write on positioned files
    uint64_t dir_pos; // directory stream cursor
    uint32_t flags;   // O_* status flags plus the FILE_FLAG_* bits below
    volatile uint32_t refs;
};

// Internal status flags kept in File::flags above the O_* bits.
#define FILE_FLAG_STORAGE_GUARDED (1u << 31)
#define FILE_FLAG_STORAGE_GUARDED_WRITE (1u << 30)

struct FileDescriptor
{
    File *file;     // null when the slot is free
    uint32_t flags; // FD_CLOEXEC
    uint32_t _reserved;
};

// The caller's registers as syscall_entry saves them on the kernel stack, in
// memory order: the return path pops the fields back in sequence. rax is
// the value the caller will see.
struct SyscallFrame
{
    uint64_t r15, r14, r13, r12, rbp, rbx;
    uint64_t arg6, arg5, arg4; // r9, r8, r10
    uint64_t rdx, rsi, rdi;    // arg3, arg2, arg1
    uint64_t rax;
    uint64_t rip, cs, rflags, rsp, ss;
};

extern "C" uint64_t syscall_handler(uint64_t syscall_num, uint64_t arg1, uint64_t arg2, uint64_t arg3,
                                    SyscallFrame *frame);
// Return-to-user check after a syscall: delivers the signals pending for the
// caller. syscall_num names the call the frame is returning from.
extern "C" void signal_check(uint64_t syscall_num, SyscallFrame *frame);
extern "C" void signal_send_current(int sig);

struct Process;
// Signal delivery under the caller-held scheduler lock (group-kill path):
// wakes Blocked/Waiting targets so a fatal signal cannot be slept through.
void signal_send_locked(Process *p, int sig);

// kill(2): a positive pid names a process, 0 the caller's process group, -1
// every process the caller may signal, a negative pid the group -pid.
[[nodiscard]] int64_t sys_kill(int64_t pid, int sig);

// Unmap a user range (VMA nodes, PTEs, frames, futex-waiter notification).
// Returns false on protected/invalid ranges.
[[nodiscard]] bool munmap_process_range(Process *p, uint64_t addr, size_t length);

// Start `path` as a new process of the calling task. argv and envp are
// kernel arrays of kernel strings (a null argv names the program by its
// path). Returns the child's pid, or -errno.
[[nodiscard]] int64_t kernel_exec(const char *path, const char *const argv[] = nullptr,
                                  const char *const envp[] = nullptr);
[[nodiscard]] bool is_file_open(const char *filename);
void shm_cleanup_process(struct Process *proc);
// Virtual address of shm slot `id` (the fixed-offset SHM area base).
uint64_t shm_slot_address(int id);
