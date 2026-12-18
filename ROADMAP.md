# uniOS Roadmap

One line per item, with the file that proves the current state. Order within a section is suggested priority, not commitment.

## Now — recently landed

- Unified regular-file `mmap`, private COW and shared dirty mappings, demand-loaded ELF execution, writeback/protection race handling, and cache-pressure coverage (`src/fs/vfs.cpp`, `src/mm/vmm.cpp`, `src/kernel/core/elf.cpp`, `src/kernel/tests/file_mmap_tests.cpp`, `src/usr/threadtest/threadtest.c`).
- Named userspace ABI baseline and compatibility matrix: `ENOSYS`, fork dispositions, process groups, sessions, waits, signals, PTYs and shell job control (`src/usr/posixtest/`, `src/kernel/sched/`, `src/fs/pty.cpp`, `src/usr/uosh/jobs.cpp`, `docs/reference/compatibility.md`).
- Static C11 sysroot and cross-toolchain with Meson/CMake/configure integration, isolated public headers, static-link probes, and upstream zlib 1.3.1 built and verified in the guest (`tools/stage_sysroot.py`, `tools/unios_cc.py`, `tools/check_cross.py`, `tools/port_zlib.py`, `docs/reference/ports.md`).
- Non-root privilege boundary for system-wide operations, with group-wide UID changes and real userspace denial tests (`src/kernel/core/syscall.cpp`, `src/kernel/sched/scheduler.cpp`, `src/usr/threadtest/threadtest.c`).
- Failure-safe configuration replacement, cached-EOF size persistence, and a write-through FAT-sector cache (`src/usr/libc/config_utils.h`, `src/fs/fat32/fat32.cpp`, `docs/reference/filesystems.md`).
- Desktop visual refresh and bounded respawn backoff for WM, menubar, and dock (`src/usr/init/init.cpp`, `src/usr/apps/`, `src/usr/dock/`).
- Native core utilities as one multi-call program staged under every command name, with a boot image that stores identical contents once, plus BRE/ERE `grep`/`sed`, deterministic `find`, `uniq`, and batching `xargs` (`src/usr/coreutils/`, `tools/mkunifs.py`, `docs/reference/utilities.md`).
- Native `uosh` as the sole production shell, with native-command pipelines, job control, scripting, interactive editing, and no duplicated coreutil builtins (`src/usr/uosh/`, `src/usr/apps/terminal/`, `docs/reference/shell.md`).
- Bounded kernel `#!` execution with interpreter argument insertion, nested-script cycle checks, and UNIFS/FAT coverage (`src/kernel/core/syscall.cpp`, `src/fs/unifs/`, `src/usr/threadtest/threadtest.c`).
- Civil time and account lookup in libc, and stored file attributes: FAT32 timestamps, read-only modes, truncation, times and single-owner confirmation, plus `setuid` (`src/usr/libc/time_calendar.c`, `src/usr/libc/passwd.c`, `src/usr/libc/fileattrs.c`, `src/fs/fat32/fat32.cpp`, `src/fs/unifs/unifs.cpp`, `src/kernel/core/syscall.cpp`).
- GNU Make 4.4.1 as a pinned static port, with native libc prerequisites and a real guest build/up-to-date/rebuild scenario (`ports/make/`, `tools/port_make.py`, `src/usr/threadtest/threadtest.c`, `docs/reference/ports.md`).
- Coreutils correctness and efficiency pass covering failure-safe links/moves, text streams, option grammar, large inputs, timestamps, and hot paths (`src/usr/coreutils/`, `src/usr/threadtest/threadtest.c`).
- HTTP-only curl 8.24.0 as a pinned static port with real guest GET/chunked/redirect/POST/large-transfer tests and explicit HTTPS rejection (`ports/curl/`, `tools/port_curl.py`, `tools/smoke_net.py`, `docs/reference/ports.md`).

## Next — the highest-leverage gaps

- **Real Unix ports**: continue from zlib, dash, make, and HTTP curl to HTTPS with real entropy, trusted time and certificate validation, and to Git. Keep each source pinned and hash-verified, add only real libc mechanisms, and prove behavior in the guest (`ports/`, `tools/port_zlib.py`, `docs/reference/ports.md`).
- **Feature discovery and compatibility profiles**: selected `sysconf`/`confstr`/`pathconf` and a real libc `uname`, backed by the named baseline rather than premature `_POSIX_VERSION` or feature macros (`src/usr/libc/`, `include/uapi/`, `src/usr/posixtest/`, `docs/reference/compatibility.md`).
- **Unix semantic audits**: blocking and interruption rules, file-description sharing, poll/epoll corner cases, filesystem atomicity, and file-VM behavior under concurrent I/O and memory pressure (`src/kernel/`, `src/fs/`, `src/mm/`, `src/usr/threadtest/threadtest.c`).
- **UTF-8 / international input end-to-end**: input remains ASCII-oriented. This needs the input path, fonts, terminal, editor, and shell (`include/uapi/input.h`, `src/usr/uosh/`, `src/usr/libgui/`, `src/usr/apps/terminal/`, `src/usr/apps/latitude/`).
- **Multiuser sessions**: turn the single-UID boundary into real account login and durable per-user permissions before broader network exposure. Do not reuse the dormant single-pass password hashing as authentication (`src/kernel/core/kuser.cpp`, `src/kernel/core/syscall.cpp`, `src/fs/`, `src/usr/init/`).

## Later

- Native build tools and self-hosting: a C compiler and the headers/startup files needed to build uniOS applications on uniOS (`toolchains/`, `src/usr/libc/`, `src/usr/user.ld`).
- TLS and certificate validation for HTTPS before Git/curl are useful on the public internet (`src/net/`, `src/usr/libc/socket.c`, `src/usr/`).
- DNS caching, richer network service policy, and per-user/global resource limits (`src/net/dns.cpp`, `src/net/`, `src/kernel/sched/`).
- Update and recovery: signed images/manifests, atomic ESP updates, A/B rollback, panic persistence, and filesystem checking (`src/bootloader/`, `tools/build_efi_image.py`, `src/kernel/core/panic.cpp`, `src/fs/`).
- MP3 decode and media/metadata improvements (`src/drivers/sound/mp3.cpp`, `src/usr/libmedia/`).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for the toolchain, build, and validation expectations. The `good-first-issue` label collects bounded work such as DNS retry/cache behavior, UDP receive queues, socket-statistics for `netstat -s`, fetch flags, and kernel log/PCI exports to userland.
