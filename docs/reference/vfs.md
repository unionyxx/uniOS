# VFS

The virtual filesystem switch lives in `src/fs/vfs.cpp`. Device files live in devfs (`src/fs/devfs.cpp`), mounted at `/dev` and `/dev/pts`; framebuffer, display, input, and sound still have dedicated syscalls. The default stdin/stdout/stderr open the kernel console device, and PTY master/slave pairs are character devices.

## Core Objects

- `VNode`: inode id, size, uid, mode, is_dir, ops table, filesystem data, and a volatile refcount.
- `VNodeOps`: read, write, readdir, poll, ioctl, lookup, create, mkdir, unlink, rename, link, symlink, readlink, truncate, sync, close, create_socket.
- `Mount`: path (63 chars plus NUL), root vnode, flags, linked list. Mount lookup picks the **longest matching path prefix**. Multiple mount entries may reference a directory vnode alias, as `/Users` does for `/data/Users`; an alias is not another filesystem instance or volume registration.

Path resolution merges relative paths against the process cwd, normalizes `.`/`..` (up to 256 segments), and walks segments through `ops->lookup` with refcounting at each hop.

## Links

`stat` and ordinary `open` follow symbolic links, including intermediate components, with relative targets resolved against the link's parent and a depth limit of eight. `lstat` and `readlink` stop at the final link. Unlink and rename also operate on the link itself rather than its target. `utimensat` follows the final link by default and honors `AT_SYMLINK_NOFOLLOW`, including for dangling links; intermediate links are always followed. `vfs_realpath` exposes the resolved physical path used by `getcwd`, while `pwd -L` can retain a logical `$PWD`. Hard links require one filesystem and a non-directory source; they share identity and data rather than copying.

## Permissions

Uid-only model: uid 0 bypasses checks; otherwise owner bits apply when the uid matches, else other bits (no groups). Defaults are `0644` for files and `0755` for directories; storage-guarded mount roots are forced to `0777`.

## Open Semantics

- `O_CREAT` creates through the parent directory's `create` op, then looks up.
- `O_TRUNC`, `ftruncate`, and path truncation refuse to resize a file while the same file is open through another vnode or has any live file mapping. The mapped-file registry covers never-faulted, clean-populated, and private-COW mappings. Truncation shares the same cache barrier: dirty pages are written back and cached pages are invalidated before the filesystem changes its storage layout; a pinned or mapped page returns `EBUSY`, and an unflushable dirty page returns `EIO` without discarding it. Explicit `utimensat`/`futimens` changes flush older dirty data before storing the selected times, so close-time writeback cannot replace them with a later write timestamp.
- `O_APPEND` anchors every write at the current EOF.
- Descriptors: 128 per process, allocation starts at fd 3.

Reads and writes snapshot the descriptor and pin the vnode under the fd lock. Regular files on uniFS and FAT32 go through the page cache; pipes and memfds call their ops directly. Growing writes update the canonical file size and propagate it to open, cached, and mapping-registry vnodes. Reopen and `stat` adopt that EOF, so mapping-only ownership cannot make a reopened file look empty or stale. Cross-process scans hold the scheduler lock to keep process/fd-table pointers stable and each fd-table lock while reading a `File` or taking a vnode reference. Process exit detaches its table under the scheduler lock and releases it only afterward, so close/reopen activity on another CPU cannot turn these scans into use-after-free.

## procfs

A read-only, dynamic procfs (`src/fs/procfs.cpp`) mounts at `/proc` during boot. It creates vnodes on lookup and formats every read from current kernel state; there are no image-backed entries or cached system-wide snapshots.

| Path | Contents |
| --- | --- |
| `/proc/self` | The calling process's pid directory, resolved directly without a symlink |
| `/proc/<pid>` | A directory for a pid currently in the scheduler process list |
| `/proc/<pid>/status` | Name, state, tgid/pid/ppid, uid/gid, process group/session and live thread count |
| `/proc/<pid>/cmdline` | NUL-separated argv strings captured by the last successful exec |
| `/proc/<pid>/environ` | NUL-separated environment strings captured by the last successful exec |
| `/proc/version` | Project version, build commit, architecture and debug/release build type |
| `/proc/uptime` | Monotonic uptime and accumulated per-CPU idle-task time, in seconds with centiseconds |
| `/proc/meminfo` | Total, free, available and used physical memory from the PMM |
| `/proc/mounts` | Live VFS mount source, target, type and read/write mode in mount-table order |

Fork and thread creation share the immutable, refcounted exec record; exec swaps it under the scheduler lock and drops the old reference after unlocking. Procfs vnodes retain only a pid, never a raw `Process *`. Status snapshots and bounded (at most 512-byte) argv/environment copies hold the scheduler lock only long enough to copy, with no allocation, VFS callback or sleep in the critical section. A failed exec leaves the old record untouched.

Reads honor the requested offset and buffer length, and may return short chunks. Dynamic file `st_size` is zero, so readers must iterate to EOF rather than trusting a size from `stat`. Lookup of an absent or already-reaped pid returns `ENOENT`; reading an already-open process file after its pid has been reaped returns `ESRCH`. A process can disappear between lookup and read, which reports the same `ESRCH`. Zombies remain enumerable with `State: Z` until reaped. Directory streams walk the live list on each entry request, so concurrent creation/reaping can naturally add, remove or shift entries.

All procfs write and truncate operations return `EROFS` when opened with sufficient permissions. Mount fields escape whitespace and backslashes with the usual octal forms.

Current limits: there is no per-process `stat`, memory-map/RSS, I/O, fd, namespace or scheduling-detail file. Cmdline and environment are exec-time kernel copies, not reads of mutable user stack memory; later libc `setenv`/`unsetenv` calls do not rewrite `/proc/<pid>/environ`.

## Page Cache

A fixed table of 512 entries, one 4 KiB page each, with last-access accounting for eviction:

- Cache entries hold vnode references and PMM-owned data pages. The cache owns the base frame reference; each mapped PTE owns another. Mapped entries cannot be evicted or purged. A file fault takes its PTE reference and drops its cache pin in one cache-lock hold.
- The dirty flag clears only after a full writeback whose snapshot is known to cover all later stores. Each entry has a write generation for `pwrite` and shared dirty faults, and writeback records whether the page was mapped at snapshot time. If the generation changed, or a mapping existed at either side of the I/O, the page stays dirty for a later flush. A short write also keeps it dirty.
- Entries in active use (reader/writer memcpy, writeback) are pinned: a pinned entry cannot be evicted or repurposed, so its (file, page) identity and data are stable across the copy. Writebacks pin across the device I/O; purges skip pinned entries and let the next pass retire them.
- Eviction is bounded: unflushable victims are aged rather than livelocked; pinned or mapped entries are never selected.
- `is_file_open` (the unlink/rename guard) also treats a file with pinned, dirty, or mapped cache entries, or any canonical mapping registration, as open. Never-faulted mappings are included even when they own no cache-page reference.
- Closing the last fd of a file purges its entries, repointing them to a still-open vnode of the same file or flushing and dropping them, and then flushes the backing block device's write cache once, so a saved-and-closed file is durable without a global sync. Cache-owned vnode drops suppress close-side purges, preventing recursive purge frames from exhausting the task kernel stack; the outer operation handles all aliases.
- `SYS_SYNC` runs each mounted filesystem's sync op (with mount roots snapshotted outside the mount lock, since fs syncs issue device I/O), flushes all dirty pages, and then commits every block device's volatile write cache via `block_dev_flush_all()`.

## Links, Deletes, Renames

- `unlink` and `rename` refuse regular files that are currently open or mapped (identity compared by file, not pointer). Socket names use independent listener state and can be unlinked while open.
- `rmdir` requires an empty directory.
- `rename` requires both parents on the same filesystem ops table and write permission.

`SYS_LSEEK` repositions a descriptor offset (`SEEK_SET/CUR/END`); it re-checks the fd table under the fd lock and returns `-9` EBADF for a reused/closed fd, `-22` EINVAL for a negative result or bad whence, and `-29` ESPIPE for pipes, sockets, and character devices. `SYS_IOCTL` dispatches to the vnode's ioctl op and returns `-25` ENOTTY when the device has none.

## Unix Socket Filesystem

An ephemeral in-memory socket filesystem (`src/fs/unixfs.cpp`) mounts at `/tmp`. AF_UNIX pathname binding uses `create_socket` to produce real `S_IFSOCK` vnodes and `DT_SOCK` directory entries with normal ownership, mode, and permission checks. A named vnode owns a reference to its Unix socket but is distinct from the listener's descriptor vnode, so `stat` and directory iteration report the name while ordinary `open` returns `ENXIO`. Closing the listener leaves a stale name that refuses new connections; unlink drops the name and its socket reference while accepted and in-flight connections continue. Filesystems without `create_socket` return `EOPNOTSUPP`.

## Pipes

`SYS_PIPE` returns a read fd and a write fd backed by a 4 KiB ring buffer (up to 64 live pipes):

- Blocking read/write sleep on data/space wait queues; EINTR on pending fatal signals.
- Read returns 0 when all write ends are closed (EOF); write fails on broken pipe.
- Closing either end wakes both queues.
- `pipe_is_ready()` reports EPOLLIN/EPOLLOUT/EPOLLHUP/EPOLLERR for epoll.

Shell pipelines use real kernel pipes. The terminal app instead runs the shell on a controlling PTY and uses nonblocking `epoll` on the master; the shell's line editor uses the PTY in raw-with-`ISIG` mode.

## memfd

`SYS_MEMFD_CREATE` creates an anonymous memory file (name up to 63 bytes) backed by up to 4096 lazily allocated pages (16 MiB). Reads/writes copy in 16 KiB chunks under the memfd lock. Truncate grows or shrinks the page array.

`SYS_MMAP` on a memfd fd:

- `MAP_SHARED` maps the backing frames with `PTE_SHARED` and bumps frame refcounts.
- `MAP_PRIVATE` copies pages into the mapping.
- `MAP_ANONYMOUS` maps fresh zeroed frames.

The window manager validates memfd-backed client buffers with `SYS_FSIZE` before mapping them.
