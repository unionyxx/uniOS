# Filesystems

Standard images mount boot content from `unifs.img` at `/` and persistent data from a FAT32 volume at `/data`. A marked live image instead mounts its FAT32 system tree at `/`. The user-facing home is `/Users/root`, and removable volumes mount under `/Volumes`. A dynamic read-only procfs mounts at `/proc`; its process and kernel-state files are documented under [VFS — procfs](vfs.md#procfs).

## uniFS — System Root

`unifs.img` is a flat read-only image (see [Boot images](images.md) for the layout). The kernel validates the header and every entry range against the image size at mount time and refuses corrupt images; `\` is normalized to `/` in entry names. Reads are direct `memcpy`s from the image at its module address.

### RAM Overlay

The boot image is never written. Writes are shadowed into a volatile RAM overlay:

- Up to 64 RAM files, 1 MiB each, names up to 63 bytes. The VFS write path enforces the 1 MiB cap up front (ENOSPC) so writes beyond it fail instead of succeeding and silently truncating at flush time.
- Writing or truncating a boot file copies it to RAM first (copy-on-write from image data).
- Sparse writes (seek past EOF, then write) zero the gap: the gap becomes readable file data and would otherwise disclose kernel heap contents.
- Delete removes RAM-only entries. A name present in the boot image is refused with `EROFS`, including a name with a RAM overlay, because there is no tombstone that could hide the boot entry afterward.
- `mkdir` creates a RAM directory entry and stores its mode and times; directories are implicit path prefixes in both tables. A file and directory cannot share one visible name.
- Rename transfers a regular RAM file's data and times. Boot entries are refused with `EROFS`; directory trees return `EOPNOTSUPP` so a file utility can use a real copy-and-delete fallback.
- Hard-link records share the target RAM entry, inode, data and times. Removing an original name hides it while aliases remain, and only the last alias removal frees the data. Symlink records carry target text and report `S_IFLNK`; `readlink` returns that text without following it.
- Readdir merges boot entries (minus shadowed ones) with RAM files.
- The RAM table is fully serialized by one spinlock: create re-validates existence under the lock (no duplicate names), delete re-validates its victim, and reads copy outside the lock with a generation counter — a concurrent realloc/free bumps the generation and the read retries, so a writer can never free a buffer an in-flight read is copying from.
- Mount-time validation rejects entries whose names are not NUL-terminated within their 64 bytes (string views would walk into the offset/size fields).
- The image records no mode bits, so a file's mode follows its content: a file that starts with an ELF header or `#!` is a program (`0755`), and anything else is a plain file (`0644`). A `#` that starts an ordinary comment does not grant execute permission. The same rule applies to files written into the overlay.
- `statfs` reports a 4096-byte preferred block size but zero total and free blocks: the image and overlay have no fixed block-device capacity to report as `df` space.

Nothing in the overlay survives reboot. Persistent settings belong on `/data`; persistent user files belong under `/Users/root`, which is backed by `/data/Users/root` when a data volume is present.

## FAT32 — Persistent Data and Live Root

`src/fs/fat32/fat32.cpp` implements FAT32 with long filenames:

- Boot sector parsing accepts 512 or 4096-byte sectors, power-of-two cluster sizes up to 128 sectors, and validates all geometry in 64-bit arithmetic so crafted values cannot wrap.
- FSInfo is validated by its three signatures and provides the free-cluster count and next-free-cluster hint; allocation starts at the hint and wraps, frees update it, and the in-memory state is marked dirty. The FSInfo sector itself is rewritten lazily by the filesystem sync op (`vfs_sync()`), not on every allocation/free.
- A per-filesystem sleeping mutex serializes every FAT/directory mutation and the read-modify-write walks behind it. Device I/O can block while the mutex is held, so contenders sleep instead of spinning with preemption disabled.
- All cluster-chain walks (lookup, readdir, read, free) are bounded by the cluster count, so cyclic chains on corrupt media terminate. Ordinary walks treat out-of-range entries as EOF; truncate instead validates the complete chain and rejects cycles, free/reserved/out-of-range links, and chains that end before the old EOF without changing the file. Each vnode keeps a read cursor under the filesystem lock, so a forward positioned read continues near the previous cluster instead of walking from the first cluster on every demand fault. Writes and truncation invalidate that cursor; backward reads restart from the file's first cluster. A write-through cache holds the active FAT sector, so consecutive entry lookups do not reread the same sector or allocate a temporary buffer for each one. FAT writes are still committed to every FAT copy immediately; a failed write invalidates the cache so the next lookup reloads from disk.
- Timestamps: every directory entry carries the creation, write and access times stored on disk, written in UTC. Creation stamps all three; writes and truncation mark the modification time for storing on close or sync. FAT keeps modification time with two-second resolution and access time as a date, so an access time is the midnight of that day. Explicit time changes flush older dirty data first, preventing close-time writeback from replacing the selected timestamp.
- Attributes: `chmod`/`fchmod` stores the read-only attribute and accepts exactly the two modes the driver reports, `0555` and `0755`; anything else is refused with `EPERM`. `mkdir` applies the same rule before creating the directory. `utimensat`/`futimens` writes the entry's write and access fields, reporting them as stored, and a negative time becomes the epoch. The root directory has no entry to store into and is refused. `chown` only confirms the single root owner.
- Capacity: `statfs` uses the cluster size as its block size and returns the total data-cluster count and current free-cluster count under the filesystem lock. There is no reserved-block subtraction and no inode-count estimate.
- Links: reserved attribute `0x40` marks hard-linked regular files and `0x80` marks symlinks. Hard links share a real cluster chain and synchronize first cluster, size and timestamps; only the last unlink frees it. Empty files receive a zeroed cluster at link creation so their identity is nonzero. Symlinks store target text in a real file. Alias discovery is a bounded directory-tree scan with cycle detection; ordinary files do not pay that cost.
- LFN: up to 20 slots per name, checksum verified before use, UTF-16 to UTF-8 conversion rejecting surrogates, fallback to the 8.3 short name. Creation generates `~1`..`~999` short-name suffixes when needed.
- Writes bypass read-modify-write for aligned full sectors and coalesce physically contiguous cluster runs into one multi-sector transfer; only head/tail partial sectors take a read-modify-write. Clusters are allocated as needed. All file I/O flows through the VFS page cache.
- Truncate accepts every size representable by the FAT32 directory entry (`0` through `UINT32_MAX`). Growth zeroes the extension in existing slack and in newly allocated clusters, including unallocated files and gaps created by sparse writes. Shrink frees whole trailing clusters, preserves data before a partial final EOF, and zeroes the rest of that retained cluster so later regrowth cannot expose old bytes. Size-to-zero also clears the directory entry's first cluster. New grow chains are prepared before attachment, and failed allocation or data/FAT/directory writes are reported with the old visible file state restored when rollback writes succeed. End-of-file writes always persist the directory size, including page-cache writeback where the cache has already updated the vnode size before calling the filesystem.

## FAT32 Live Root

Before initializing UNIFS, the kernel scans eligible FAT32 partitions and then superfloppy volumes. A candidate must contain a regular `/LIVE.ROOT` with the exact `uniOS live root v1` signature and an executable regular `/bin/init.elf`. Invalid markers are rejected without mounting the candidate. A valid live root is mounted once and is not replaced by a late over-mount after userspace setup has begun.

The live root's `/data` directory is mounted at `/data` with the storage guard, using a vnode from the same FAT instance rather than initializing the device again. `/Users` then aliases `/data/Users` normally. Root and data volume records can therefore share one source device without sharing independent locks or free-space state. The live device is excluded from both ordinary data discovery and `/Volumes` mounting, including failure paths.

All root writes use FAT32's existing persistent semantics. FAT32 does not retain UNIFS content-derived execute rules, general Unix owners, or arbitrary mode bits; live mode and timestamp behavior is the FAT behavior described above. See [Boot images](images.md) for image generation and external-OS interoperability.

## /data Mount Discovery

Labels: the boot ESP is `UNI_OS`; the standard data volume is `UNI_DATA`. After mounting a UNIFS `/`, the kernel ensures the boot directories and `/data` exist in the RAM overlay, then mounts the persistent volume in three phases, each scanning partitions first and then whole disks. A live root instead uses the alias protocol described above and does not run this discovery on its own device:

1. **Phase 0**: FAT32 volume labeled exactly `UNI_DATA`.
2. **Phase 1**: any FAT32 volume except the boot label `UNI_OS`.
3. **Phase 2**: even the boot FAT32 volume (logged as a fallback).

If the first attempt fails, late USB storage is settled (poll bursts + partition rescan) and the mount retries; the deferred boot task retries once more. With nothing mounted, settings become session-only (writes land in the volatile RAM overlay).

The `/data` mount is storage-guarded (see below) and registered once with the `SYSTEM_DATA` volume flag. The data device is excluded from removable mounting. Other FAT32 volumes mount read-write at `/Volumes/<label>` with collision suffixes; generated mount paths are capped at 63 characters plus NUL so the VFS and volume records contain the same complete path.

## Boot and User Directory Layout

The kernel creates `/Library`, `/Applications`, `/Volumes`, `/private`, `/private/tmp`, and `/private/var` in the boot namespace. `/Library` and `/Applications` do not contain duplicate application installations: executables remain in `/bin` and shared assets remain in `/usr/share`. The ephemeral Unix socket filesystem stays mounted at `/tmp`; it is not aliased to `/private/tmp`.

Before data discovery, the kernel also creates a volatile `/Users/root` and these eight canonical folders:

- `Desktop`
- `Documents`
- `Downloads`
- `Library`
- `Movies`
- `Music`
- `Pictures`
- `Public`

After `/data` mounts, the kernel ensures `/data/Users`, looks up that directory vnode, and mounts the same vnode at `/Users` with `VFS_MOUNT_FLAG_STORAGE_GUARDED`. It does not initialize FAT32 again and does not register a second volume. It then seeds `/Users/root` and all eight folders through the alias, including when the data mount arrives late. An alias setup failure only logs a warning: the successful `/data` mount and its settings remain usable, the data-device retry loop stops, and the previously created volatile home stays in place.

On a no-data ISO boot, `/Users/root` and its folders therefore remain usable but last only for that session. The WM repeats the canonical-folder seeding whenever writable storage is enabled. Existing `/data/Desktop`, `/data/Documents`, and other legacy user folders, plus all existing `/data` configuration paths, are preserved for manual migration; no files are moved automatically.

## Storage Guard

A global storage access mode gates guarded mounts (`src/fs/storage_guard.cpp`):

| Mode | Effect |
| --- | --- |
| `OFF` (0) | Guarded devices hidden from the volume list |
| `READ_ONLY` (1) | Reads allowed, writes refused |
| `WRITABLE` (2, default) | Full access |

Guarded opens re-check the mode on every read/write/readdir through descriptor flags. The `/Users` alias has the same guard as `/data`; the volatile no-data home is unguarded. `SYS_STORAGE_SET_MODE` is restricted to the window manager; the Preferences app requests changes through the shared registry, and the WM applies them (prompting the user when storage was disabled).

Storage modes are not retroactive mapping revocations. A guarded regular-file mapping is authorized when `mmap` or `mprotect` grants write access. An established mapping is not write-protected by a later mode change, and its cache writes and writeback continue. Callers that must honor a new mode immediately must stop using those mappings explicitly.

## Configuration Replacement

Configuration writes use a temporary file and a previous-generation backup rather than truncating the destination. The writer syncs `<path>.tmp`, removes any stale backup, renames the primary to `<path>.bak`, installs the temporary file as the new primary, then removes the backup and syncs again. A failed rename leaves the original file intact and reports failure; the writer never falls back to a destructive direct write. If interruption leaves no primary but a backup remains, `cfg_read_text_file` recovers the backup when the primary lookup returns `ENOENT`. This is a recovery protocol, not a filesystem journal or an atomic transaction across multiple configuration files. Open-file rename exclusion can reject a replacement without changing the current configuration.

## User Database

`/etc/passwd` and `/etc/group` are ordinary files of the boot image, read by libc for `getpwnam` and the other account lookups. They hold one root account with a password marker of `*`, and `/etc/shadow` is empty, so nothing in them is a secret. On a standard boot, a runtime change goes to the RAM overlay and is not persisted. On a FAT32 live root it is an ordinary persistent FAT write, subject to that filesystem's metadata limits. See [Processes](processes.md#uid-model-and-privilege-boundary).
