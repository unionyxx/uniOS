#include <kernel/cpu.h>
#include <kernel/fs/procfs.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/time/timekeeping.h>
#include <kernel/time/timer.h>
#include <libk/kstring.h>
#include <uapi/dirent.h>
#include <uapi/errno.h>

#ifndef UNIOS_VERSION
#define UNIOS_VERSION "unknown"
#endif

namespace {

constexpr size_t PROC_READ_CHUNK = 512;
constexpr uint64_t PROC_ROOT_INODE = 1;
constexpr uint64_t PROC_PID_INODE_SHIFT = 4;

enum class ProcFileKind : uint64_t
{
    Directory = 0,
    Status = 1,
    Cmdline = 2,
    Environ = 3,
    Version = 4,
    Uptime = 5,
    Meminfo = 6,
    Mounts = 7,
};

struct TextWriter
{
    char *data;
    size_t capacity;
    size_t length = 0;
    bool overflow = false;
};

void writer_char(TextWriter &writer, char value)
{
    if (writer.length + 1 >= writer.capacity) {
        writer.overflow = true;
        return;
    }
    writer.data[writer.length++] = value;
}

void writer_string(TextWriter &writer, const char *value)
{
    if (!value)
        value = "";
    while (*value)
        writer_char(writer, *value++);
}

void writer_u64(TextWriter &writer, uint64_t value)
{
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count != 0)
        writer_char(writer, digits[--count]);
}

int writer_finish(TextWriter &writer)
{
    if (writer.capacity != 0)
        writer.data[writer.length] = '\0';
    return writer.overflow ? -EOVERFLOW : 0;
}

uint64_t proc_pid(const VNode *node)
{
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(node->fs_data));
}

uint64_t proc_inode(uint64_t pid, ProcFileKind kind)
{
    return (pid << PROC_PID_INODE_SHIFT) | static_cast<uint64_t>(kind);
}

bool parse_pid(const char *name, uint64_t &pid)
{
    if (!name || *name == '\0')
        return false;
    uint64_t value = 0;
    for (const char *p = name; *p; p++) {
        if (*p < '0' || *p > '9')
            return false;
        const uint64_t digit = static_cast<uint64_t>(*p - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    pid = value;
    return true;
}

bool pid_exists(uint64_t pid)
{
    const uint64_t flags = scheduler_big_lock_irqsave();
    const bool found = process_find_by_pid_locked(pid) != nullptr;
    scheduler_big_unlock_irqrestore(flags);
    return found;
}

void fill_dirent(VfsDirent *out, uint64_t inode, uint8_t type, const char *name)
{
    kstring::zero_memory(out, sizeof(*out));
    out->ino = inode;
    out->type = type;
    kstring::strncpy(out->name, name, sizeof(out->name) - 1);
}

void fill_pid_dirent(VfsDirent *out, uint64_t pid)
{
    char name[21];
    TextWriter writer{name, sizeof(name)};
    writer_u64(writer, pid);
    (void)writer_finish(writer);
    fill_dirent(out, proc_inode(pid, ProcFileKind::Directory), DT_DIR, name);
}

int64_t reject_write(VNode *, const void *, uint64_t, uint64_t, File *)
{
    return -EROFS;
}

int reject_truncate(VNode *, uint64_t)
{
    return -EROFS;
}

int64_t copy_text(void *buf, uint64_t size, uint64_t offset, const char *text, size_t length)
{
    if (offset >= length || size == 0)
        return 0;
    size_t count = length - static_cast<size_t>(offset);
    if (size < count)
        count = static_cast<size_t>(size);
    kstring::memcpy(buf, text + offset, count);
    return static_cast<int64_t>(count);
}

int64_t copy_blob(uint64_t pid, bool environment, void *buf, uint64_t size, uint64_t offset)
{
    if (size == 0)
        return 0;
    size_t count = size < PROC_READ_CHUNK ? static_cast<size_t>(size) : PROC_READ_CHUNK;

    // The process-list lock pins the Process and therefore its exec-info
    // reference. Copy a bounded chunk before dropping it; no allocation,
    // VFS callback or sleep happens in this critical section.
    const uint64_t flags = scheduler_big_lock_irqsave();
    Process *process = process_find_by_pid_locked(pid);
    if (!process) {
        scheduler_big_unlock_irqrestore(flags);
        return -ESRCH;
    }
    const ProcessExecInfo *info = process->exec_info;
    const char *data = info ? (environment ? info->environ : info->cmdline) : nullptr;
    const size_t length = info ? (environment ? info->environ_size : info->cmdline_size) : 0;
    if (!data || offset >= length) {
        scheduler_big_unlock_irqrestore(flags);
        return 0;
    }
    const size_t available = length - static_cast<size_t>(offset);
    if (count > available)
        count = available;
    kstring::memcpy(buf, data + offset, count);
    scheduler_big_unlock_irqrestore(flags);
    return static_cast<int64_t>(count);
}

struct ProcessSnapshot
{
    uint64_t pid;
    uint64_t parent_pid;
    uint64_t leader_pid;
    uint64_t pgid;
    uint64_t sid;
    uint32_t uid;
    uint32_t gid;
    uint32_t threads;
    ProcessState state;
    char name[32];
};

bool snapshot_process(uint64_t pid, ProcessSnapshot &snapshot)
{
    const uint64_t flags = scheduler_big_lock_irqsave();
    Process *process = process_find_by_pid_locked(pid);
    if (!process) {
        scheduler_big_unlock_irqrestore(flags);
        return false;
    }

    snapshot.pid = process->pid;
    snapshot.parent_pid = process->parent_pid;
    snapshot.leader_pid = process->leader_pid;
    snapshot.pgid = process->pgid;
    snapshot.sid = process->sid;
    snapshot.uid = process->uid;
    snapshot.gid = process->gid;
    snapshot.state = process->state;
    kstring::memcpy(snapshot.name, process->name, sizeof(snapshot.name));
    snapshot.name[sizeof(snapshot.name) - 1] = '\0';
    snapshot.threads = 0;
    Process *scan = scheduler_get_process_list();
    if (scan) {
        do {
            if (scan->leader_pid == process->leader_pid && scan->state != ProcessState_Zombie)
                snapshot.threads++;
            scan = scan->next;
        } while (scan != scheduler_get_process_list());
    }
    scheduler_big_unlock_irqrestore(flags);

    for (size_t i = 0; snapshot.name[i]; i++) {
        if (snapshot.name[i] == '\n' || snapshot.name[i] == '\r' || snapshot.name[i] == '\t')
            snapshot.name[i] = ' ';
    }
    return true;
}

const char *state_text(ProcessState state)
{
    switch (state) {
        case ProcessState_Ready:
        case ProcessState_Running:
            return "R (running)";
        case ProcessState_Blocked:
        case ProcessState_Sleeping:
        case ProcessState_Waiting:
            return "S (sleeping)";
        case ProcessState_Zombie:
            return "Z (zombie)";
        case ProcessState_Stopped:
            return "T (stopped)";
    }
    return "? (unknown)";
}

int format_status(const ProcessSnapshot &snapshot, char *out, size_t capacity, size_t &length)
{
    TextWriter writer{out, capacity};
    writer_string(writer, "Name:\t");
    writer_string(writer, snapshot.name);
    writer_char(writer, '\n');
    writer_string(writer, "State:\t");
    writer_string(writer, state_text(snapshot.state));
    writer_char(writer, '\n');
    writer_string(writer, "Tgid:\t");
    writer_u64(writer, snapshot.leader_pid);
    writer_char(writer, '\n');
    writer_string(writer, "Pid:\t");
    writer_u64(writer, snapshot.pid);
    writer_char(writer, '\n');
    writer_string(writer, "PPid:\t");
    writer_u64(writer, snapshot.parent_pid);
    writer_char(writer, '\n');
    writer_string(writer, "Uid:\t");
    for (int i = 0; i < 4; i++) {
        if (i != 0)
            writer_char(writer, '\t');
        writer_u64(writer, snapshot.uid);
    }
    writer_char(writer, '\n');
    writer_string(writer, "Gid:\t");
    for (int i = 0; i < 4; i++) {
        if (i != 0)
            writer_char(writer, '\t');
        writer_u64(writer, snapshot.gid);
    }
    writer_char(writer, '\n');
    writer_string(writer, "Pgid:\t");
    writer_u64(writer, snapshot.pgid);
    writer_string(writer, "\nSid:\t");
    writer_u64(writer, snapshot.sid);
    writer_string(writer, "\nThreads:\t");
    writer_u64(writer, snapshot.threads);
    writer_char(writer, '\n');
    const int result = writer_finish(writer);
    length = writer.length;
    return result;
}

uint64_t idle_ticks()
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < CONFIG_SMP_MAX_CPUS; i++) {
        if (!g_cpus[i].online)
            continue;
        Process *idle = __atomic_load_n(&g_cpus[i].idle, __ATOMIC_ACQUIRE);
        if (!idle)
            continue;
        const uint64_t ticks = __atomic_load_n(&idle->cpu_time, __ATOMIC_RELAXED);
        if (UINT64_MAX - total < ticks)
            return UINT64_MAX;
        total += ticks;
    }
    return total;
}

void writer_two_digits(TextWriter &writer, uint64_t value)
{
    writer_char(writer, static_cast<char>('0' + (value / 10) % 10));
    writer_char(writer, static_cast<char>('0' + value % 10));
}

int format_global(ProcFileKind kind, char *out, size_t capacity, size_t &length)
{
    TextWriter writer{out, capacity};
    switch (kind) {
        case ProcFileKind::Version:
            writer_string(writer, "uniOS version " UNIOS_VERSION " (" GIT_COMMIT ") x86_64");
#ifdef DEBUG
            writer_string(writer, " debug");
#else
            writer_string(writer, " release");
#endif
            writer_char(writer, '\n');
            break;
        case ProcFileKind::Uptime: {
            const uint64_t uptime_ns = timekeeping_monotonic_ns();
            const uint64_t idle = idle_ticks();
            const uint64_t frequency = timer_get_frequency() ? timer_get_frequency() : 1;
            writer_u64(writer, uptime_ns / 1000000000ULL);
            writer_char(writer, '.');
            writer_two_digits(writer, (uptime_ns % 1000000000ULL) / 10000000ULL);
            writer_char(writer, ' ');
            writer_u64(writer, idle / frequency);
            writer_char(writer, '.');
            writer_two_digits(writer, ((idle % frequency) * 100) / frequency);
            writer_char(writer, '\n');
            break;
        }
        case ProcFileKind::Meminfo: {
            const uint64_t total = pmm_get_total_memory();
            const uint64_t free_memory = pmm_get_free_memory();
            const uint64_t used = total >= free_memory ? total - free_memory : 0;
            writer_string(writer, "MemTotal:\t");
            writer_u64(writer, total / 1024);
            writer_string(writer, " kB\nMemFree:\t");
            writer_u64(writer, free_memory / 1024);
            writer_string(writer, " kB\nMemAvailable:\t");
            writer_u64(writer, free_memory / 1024);
            writer_string(writer, " kB\nMemUsed:\t");
            writer_u64(writer, used / 1024);
            writer_string(writer, " kB\n");
            break;
        }
        default:
            return -EINVAL;
    }
    const int result = writer_finish(writer);
    length = writer.length;
    return result;
}

void writer_mount_field(TextWriter &writer, const char *field)
{
    for (; *field; field++) {
        const char *escape = nullptr;
        switch (*field) {
            case ' ':
                escape = "\\040";
                break;
            case '\t':
                escape = "\\011";
                break;
            case '\n':
                escape = "\\012";
                break;
            case '\\':
                escape = "\\134";
                break;
            default:
                writer_char(writer, *field);
                break;
        }
        if (escape)
            writer_string(writer, escape);
    }
}

int format_mount(const VfsMountInfo &mount, char *out, size_t capacity, size_t &length)
{
    TextWriter writer{out, capacity};
    writer_mount_field(writer, mount.source);
    writer_char(writer, ' ');
    writer_mount_field(writer, mount.path);
    writer_char(writer, ' ');
    writer_string(writer, mount.fs_type);
    writer_string(writer, " rw 0 0\n");
    const int result = writer_finish(writer);
    length = writer.length;
    return result;
}

int64_t read_mounts(void *buf, uint64_t size, uint64_t offset)
{
    if (size == 0)
        return 0;
    size_t capacity = size < PROC_READ_CHUNK ? static_cast<size_t>(size) : PROC_READ_CHUNK;
    size_t used = 0;
    uint64_t index = 0;

    while (used < capacity) {
        VfsMountInfo mount;
        const int result = vfs_get_mount_info(index, &mount);
        if (result == -ENOENT)
            break;
        if (result < 0)
            return used != 0 ? static_cast<int64_t>(used) : result;

        char line[1024];
        size_t line_length = 0;
        const int format_result = format_mount(mount, line, sizeof(line), line_length);
        if (format_result < 0)
            return used != 0 ? static_cast<int64_t>(used) : format_result;
        if (offset >= line_length) {
            offset -= line_length;
            index++;
            continue;
        }

        const size_t remaining = line_length - static_cast<size_t>(offset);
        size_t count = remaining;
        if (count > capacity - used)
            count = capacity - used;
        kstring::memcpy(static_cast<char *>(buf) + used, line + offset, count);
        used += count;
        offset = 0;
        if (count != remaining || used == capacity)
            break;
        index++;
    }
    return static_cast<int64_t>(used);
}

extern VNodeOps proc_root_ops;
extern VNodeOps proc_process_dir_ops;
extern VNodeOps proc_status_ops;
extern VNodeOps proc_cmdline_ops;
extern VNodeOps proc_environ_ops;
extern VNodeOps proc_global_ops;

VNode *make_process_node(uint64_t pid, ProcFileKind kind)
{
    if (!pid_exists(pid))
        return nullptr;
    VNodeOps *ops = &proc_process_dir_ops;
    bool is_dir = true;
    switch (kind) {
        case ProcFileKind::Directory:
            break;
        case ProcFileKind::Status:
            ops = &proc_status_ops;
            is_dir = false;
            break;
        case ProcFileKind::Cmdline:
            ops = &proc_cmdline_ops;
            is_dir = false;
            break;
        case ProcFileKind::Environ:
            ops = &proc_environ_ops;
            is_dir = false;
            break;
        default:
            return nullptr;
    }

    VNode *node = vfs_create_vnode(proc_inode(pid, kind), 0, is_dir, ops, reinterpret_cast<void *>(pid));
    if (node)
        node->mode = is_dir ? (static_cast<uint32_t>(S_IFDIR) | 0555u) : (static_cast<uint32_t>(S_IFREG) | 0444u);
    return node;
}

VNode *make_global_node(ProcFileKind kind)
{
    VNode *node = vfs_create_vnode(static_cast<uint64_t>(kind), 0, false, &proc_global_ops,
                                   reinterpret_cast<void *>(static_cast<uintptr_t>(kind)));
    if (node)
        node->mode = static_cast<uint32_t>(S_IFREG) | 0444u;
    return node;
}

VNode *root_lookup(VNode *, const char *name)
{
    if (kstring::strcmp(name, "self") == 0) {
        Process *current = process_get_current();
        return current ? make_process_node(current->pid, ProcFileKind::Directory) : nullptr;
    }
    if (kstring::strcmp(name, "version") == 0)
        return make_global_node(ProcFileKind::Version);
    if (kstring::strcmp(name, "uptime") == 0)
        return make_global_node(ProcFileKind::Uptime);
    if (kstring::strcmp(name, "meminfo") == 0)
        return make_global_node(ProcFileKind::Meminfo);
    if (kstring::strcmp(name, "mounts") == 0)
        return make_global_node(ProcFileKind::Mounts);

    uint64_t pid = 0;
    return parse_pid(name, pid) ? make_process_node(pid, ProcFileKind::Directory) : nullptr;
}

int root_getdent(VNode *, uint64_t index, VfsDirent *out)
{
    static constexpr const char *names[] = {"self", "version", "uptime", "meminfo", "mounts"};
    static constexpr ProcFileKind kinds[] = {ProcFileKind::Directory, ProcFileKind::Version, ProcFileKind::Uptime,
                                             ProcFileKind::Meminfo, ProcFileKind::Mounts};
    constexpr size_t fixed_count = sizeof(names) / sizeof(names[0]);
    if (index < fixed_count) {
        const bool self = index == 0;
        uint64_t inode = static_cast<uint64_t>(kinds[index]);
        if (self) {
            Process *current = process_get_current();
            inode = current ? proc_inode(current->pid, ProcFileKind::Directory) : PROC_ROOT_INODE;
        }
        fill_dirent(out, inode, self ? DT_DIR : DT_REG, names[index]);
        return 0;
    }

    const uint64_t wanted = index - fixed_count;
    uint64_t seen = 0;
    uint64_t pid = 0;
    bool found = false;
    const uint64_t flags = scheduler_big_lock_irqsave();
    Process *start = scheduler_get_process_list();
    if (start) {
        Process *process = start;
        do {
            if (seen++ == wanted) {
                pid = process->pid;
                found = true;
                break;
            }
            process = process->next;
        } while (process != start);
    }
    scheduler_big_unlock_irqrestore(flags);
    if (!found)
        return -ENOENT;
    fill_pid_dirent(out, pid);
    return 0;
}

VNode *process_dir_lookup(VNode *dir, const char *name)
{
    ProcFileKind kind;
    if (kstring::strcmp(name, "status") == 0)
        kind = ProcFileKind::Status;
    else if (kstring::strcmp(name, "cmdline") == 0)
        kind = ProcFileKind::Cmdline;
    else if (kstring::strcmp(name, "environ") == 0)
        kind = ProcFileKind::Environ;
    else
        return nullptr;
    return make_process_node(proc_pid(dir), kind);
}

int process_dir_getdent(VNode *dir, uint64_t index, VfsDirent *out)
{
    static constexpr const char *names[] = {"status", "cmdline", "environ"};
    static constexpr ProcFileKind kinds[] = {ProcFileKind::Status, ProcFileKind::Cmdline, ProcFileKind::Environ};
    if (index >= sizeof(names) / sizeof(names[0]))
        return -ENOENT;
    const uint64_t pid = proc_pid(dir);
    if (!pid_exists(pid))
        return -ESRCH;
    fill_dirent(out, proc_inode(pid, kinds[index]), DT_REG, names[index]);
    return 0;
}

int64_t process_file_read(VNode *node, void *buf, uint64_t size, uint64_t offset, File *)
{
    if (node->ops == &proc_cmdline_ops)
        return copy_blob(proc_pid(node), false, buf, size, offset);
    if (node->ops == &proc_environ_ops)
        return copy_blob(proc_pid(node), true, buf, size, offset);
    if (node->ops != &proc_status_ops)
        return -EINVAL;

    ProcessSnapshot snapshot;
    if (!snapshot_process(proc_pid(node), snapshot))
        return -ESRCH;
    char text[512];
    size_t length = 0;
    const int result = format_status(snapshot, text, sizeof(text), length);
    return result < 0 ? result : copy_text(buf, size, offset, text, length);
}

int64_t global_file_read(VNode *node, void *buf, uint64_t size, uint64_t offset, File *)
{
    const auto kind = static_cast<ProcFileKind>(reinterpret_cast<uintptr_t>(node->fs_data));
    if (kind == ProcFileKind::Mounts)
        return read_mounts(buf, size, offset);
    char text[512];
    size_t length = 0;
    const int result = format_global(kind, text, sizeof(text), length);
    return result < 0 ? result : copy_text(buf, size, offset, text, length);
}

VNodeOps proc_root_ops = {.getdent = root_getdent, .lookup = root_lookup};
VNodeOps proc_process_dir_ops = {.getdent = process_dir_getdent, .lookup = process_dir_lookup};
VNodeOps proc_status_ops = {.read = process_file_read, .write = reject_write, .truncate = reject_truncate};
VNodeOps proc_cmdline_ops = {.read = process_file_read, .write = reject_write, .truncate = reject_truncate};
VNodeOps proc_environ_ops = {.read = process_file_read, .write = reject_write, .truncate = reject_truncate};
VNodeOps proc_global_ops = {.read = global_file_read, .write = reject_write, .truncate = reject_truncate};

} // namespace

int procfs_init()
{
    VNode *root = vfs_create_vnode(PROC_ROOT_INODE, 0, true, &proc_root_ops, nullptr);
    if (!root)
        return -ENOMEM;
    root->mode = static_cast<uint32_t>(S_IFDIR) | 0555u;
    const int result = vfs_mount_ex("/proc", root, 0, "proc");
    if (result != 0)
        vfs_close_vnode(root);
    return result;
}
