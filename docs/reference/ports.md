# Porting Static C Software

uniOS provides a small static C11 sysroot for native x86-64 programs. It is a starting point for ports, not a POSIX compatibility layer or a complete ISO C implementation. The in-tree graphical C++ applications use separate libraries and are outside this sysroot's scope.

Third-party source stays outside the repository. Recipes build upstream zlib 1.3.1 and dash 0.5.12 and run them as guest tests; see [Upstream zlib](#upstream-zlib) and [Upstream dash](#upstream-dash).

## Build the Sysroot

The sysroot uses the same libc, startup object, and linker script as in-tree userspace:

```sh
meson setup build/debug --cross-file toolchains/llvm.ini --buildtype debug
meson compile -C build/debug sysroot
```

The generated tree is `build/debug/sysroot`. It is derived output: do not edit it or add it to source control. A release sysroot can be generated from `build/release` in the same way.

| Path | Contents |
| --- | --- |
| `include/` | Reviewed public C, `sys/`, and `uapi/` headers |
| `lib/crt0.o` | Real x86-64 startup object extracted from the built runtime |
| `lib/libc.a` | Self-contained static uniOS libc archive |
| `lib/libm.a`, `lib/libpthread.a` | Empty compatibility archives; their implementations are already in libc |
| `lib/user.ld` | Static executable linker script |
| `bin/x86_64-unios-*` | Compiler and LLVM bin-tool launchers |
| `share/meson/unios.ini` | Configured Meson cross file |
| `share/cmake/unios.cmake` | CMake toolchain file |
| `share/autoconf/unios.site` | Minimal Autoconf `config.site` |

The public-header allowlist is in `tools/stage_sysroot.py`. Adding a header to the sysroot is an API decision, not a recursive copy of the kernel include tree. Kernel internals, app-local headers, and C++-only helpers are excluded. The staging tool also materializes a regular libc archive when Meson built a thin archive, so the sysroot does not refer back to build-directory objects.

## Compile and Link

Use an absolute path for convenience when invoking tools from another source tree:

```sh
SYSROOT="$(pwd)/build/debug/sysroot"
"$SYSROOT/bin/x86_64-unios-cc" -O2 -ffunction-sections -fdata-sections hello.c -o hello.elf
```

The compiler launcher uses Clang and LLD with these rules:

- The Clang target is `x86_64-unknown-none-elf`, matching in-tree userspace's bare-metal ELF code model; `__unios__` identifies the operating system. The default language mode is freestanding C11.
- `__unios__` is defined to `1`. Linux, Unix, and POSIX feature-test macros are not defined by the toolchain.
- Only Clang's resource headers and the sysroot's `include/` are default include directories. Host include and library environment variables are cleared.
- Links use `crt0.o`, `user.ld`, and `libc.a` from the same sysroot. Host startup files and default host libraries are not used.
- Output is static `ET_EXEC`. There is no `PT_INTERP` or `PT_DYNAMIC`.
- `-shared`, PIE options, explicit dynamic-loader options, and `-ldl` fail with a diagnostic instead of producing an unsupported binary.

The staged compiler finds its sysroot relative to its own `bin/` directory. To invoke `tools/unios_cc.py` directly from the source tree, set `UNIOS_SYSROOT` to a staged tree. `UNIOS_CLANG` can select a different Clang executable.

Available launchers include `cc`/`gcc`, `ar`, `ranlib`, `strip`, `readelf`, `nm`, and `objcopy` with the `x86_64-unios-` prefix. The non-compiler launchers dispatch to their LLVM equivalents on `PATH`, with overrides named `UNIOS_AR`, `UNIOS_RANLIB`, `UNIOS_STRIP`, `UNIOS_READELF`, `UNIOS_NM`, and `UNIOS_OBJCOPY`.

Do not execute the resulting program on the build host. It is a uniOS executable and needs uniOS runtime validation.

## Upstream zlib

`ports/zlib/recipe.json` pins the unmodified upstream zlib 1.3.1 release at <https://zlib.net/fossils/zlib-1.3.1.tar.gz>, with SHA-256 `9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23`. No upstream tarball or source is committed. `tools/port_zlib.py` downloads to the build directory, verifies the hash before extraction, rejects unsafe archive members, and keeps both upstream source and all build products out of the source tree. A first build needs network access; later builds can use the verified cached archive.

Build the port after configuring a uniOS build directory:

```sh
meson compile -C build/debug ports-zlib
meson compile -C build/debug ports-dash
# `ports` is an alias that builds both ports.
```

The explicit port target emits these files in `build/debug/` (or the corresponding release build directory):

| Output | Contents |
| --- | --- |
| `libz.a` | Standalone regular static archive with all 15 upstream library objects |
| `zlib-example.elf` | Upstream `test/example.c`, statically linked as x86-64 `ET_EXEC` |
| `minigzip.elf` | Upstream `test/minigzip.c`, statically linked as x86-64 `ET_EXEC` |
| `zlib-host-fixture.gz`, `zlib-host-fixture.expected` | Deterministic host-generated gzip fixture and its 9000-byte expected payload |
| `zlib-LICENSE` | Upstream zlib license |

The default `both` backend first uses zlib's hand-written `configure` script with `CHOST=x86_64-unios`, the staged prefixed tools, and `--static`, then runs `make static`. It does not use Autoconf and never runs `make test` on the host. The driver checks the configure log for the static configuration and the successful `size_t` probe, which is the branch that prevents configure's only target-execution fallback. It also rejects shared outputs and inspects the archive members, exported symbols, ELF type, architecture, program headers, and dynamic dependencies.

The same target independently generates an out-of-tree Meson project and repeats the static compile, link, and artifact checks with the staged Meson cross file. If Meson emits a thin archive, the driver exports its verified members into a standalone regular `libz.a`. Direct invocations of `tools/port_zlib.py` can select `--backend configure`, `--backend meson`, or `--backend both`; see `--help` for the output arguments. The recipe does not invoke upstream CMake or claim CMake validation.

Boot images stage the executables as `/bin/zlib-example.elf` and `/bin/minigzip.elf`, the fixture under `/usr/share/zlib/`, and the license under `/usr/share/licenses/zlib/`. Debug boots run the threadtest `zlib` scenario, which:

- executes upstream `example` and validates its version, compression, gzip, inflate, sync, and dictionary output;
- compresses and decompresses a 32769-byte binary file with minigzip and compares every roundtrip byte;
- decompresses the host-generated gzip fixture with minigzip and compares it to the staged expected bytes.

The summary's `zlib=PASS` token is a required smoke marker and `zlib=FAIL` fails immediately. These tests run only inside uniOS; host-side checks never execute target programs. The port is static-only and currently covers upstream's library, example, and minigzip, not the additional contrib programs or the `infcover` coverage test.

## Upstream dash

`ports/dash/recipe.json` pins the unmodified upstream dash 0.5.12 release at <http://gondor.apana.org.au/~herbert/dash/files/dash-0.5.12.tar.gz>, with SHA-256 `6a474ac46e8b0b32916c4c60df694c82058d3297d8b385b74508030ca4a8f28a`. This is the release archive, not the smaller kernel.org source snapshot. `tools/port_dash.py` follows the zlib recipe rules: downloads and extracted source stay under the ignored build directory, cached and downloaded hashes must match, archive paths and member types are validated, and no upstream source, tarball, or binary is committed.

Build it with `meson compile -C build/debug ports-dash` or through the combined `ports` alias. The target emits `dash.elf` and `dash-COPYING` in the build directory. Boot images stage the executable as `/bin/dash.elf`, the license as `/usr/share/licenses/dash/COPYING`, and the in-tree runtime fixture as `/usr/share/dash/runtime.sh`.

The driver uses the release's own Autoconf configure script with distinct build and host triplets, `CC_FOR_BUILD` for native generator helpers, and the staged uniOS compiler and tools. It requires cross mode and successful compile/link probes for the actual sysroot implementations used below. It never executes a target binary on the host. The selected build is static and uses no libedit; filename matching and globbing use dash's own upstream implementations rather than libc `fnmatch`/`glob`. There are no dash source patches or semantic test accommodations. The driver checks the configure results and the final x86-64 static `ET_EXEC`, including the absence of `PT_INTERP`, `PT_DYNAMIC`, and shared-library dependencies.

Debug boots run the threadtest `dash` scenario, which covers:

- noninteractive builtins, integer and decimal-floating `printf`, `test`, variables, input and output redirection, nested external execution, `$?`, command-not-found/exit statuses, and `~user` expansion from the account database;
- a real staged script with arithmetic, a loop, a function, permission tests, upstream globbing, `umask`, `times`, and an external command;
- an interactive dash on a controlling PTY running upstream `jobs`, `bg`, and `fg` against stopped and running native child processes, followed by a clean `exit`, hangup, and reap.

`dash=PASS` is a required smoke marker and `dash=FAIL` fails immediately. This is a working runtime slice, not upstream's complete test suite or a claim of POSIX shell conformance. The native `/bin/uosh` is the only Terminal and login shell; dash remains an independent validation port. Tilde expansion of `~user` takes the home directory from libc's `getpwnam`. The port does not provide libedit-backed history or `fc`, resource limits through `getrlimit`/`ulimit`, shared-address-space `vfork`, or libc `fnmatch`/`glob`; configure and upstream's own conditional code select the corresponding supported paths. `vfork()` is the POSIX-permitted independent-address-space form implemented with native `fork()`.

The supporting libc surface remains deliberately narrow. `wait3` accepts only a null rusage pointer, `faccessat` supports `AT_FDCWD` (and absolute paths regardless of the ignored descriptor), there are no supplementary groups, and uid/gid each have one real/effective value under the native credential model. Decimal floating conversions support `%f`, `%e`, and `%g` with at most 18 digits of precision; hexadecimal `%a` conversions and out-of-range fixed conversions report errors instead of printing fabricated text. `times()` reports timer-sampled user/system CPU time and waited-child time in `CLK_TCK` units, not cycle-exact hardware accounting.

## Upstream GNU Make

`ports/make/recipe.json` pins unmodified GNU Make 4.4.1 at <https://ftp.gnu.org/gnu/make/make-4.4.1.tar.gz>, with SHA-256 `dd16fb1d67bfab79a72f5e8390735c49e3e8e70b4945a15ab1f81ddb78658fb3`. `tools/port_make.py` follows the same verified-download, safe-extraction, out-of-tree, cross-only model as dash. It emits `make.elf` and `make-COPYING` and checks that the result is a static x86-64 `ET_EXEC` without an interpreter, dynamic section, or shared-library dependency.

Build it with `meson compile -C build/debug ports-make`, or through the combined `ports` alias. Boot images stage `/bin/make.elf`, `/bin/make`, the license under `/usr/share/licenses/make/`, and the deterministic runtime fixture under `/usr/share/make/runtime.mk`.

The first port is deliberately sequential and bounded. Its configure/build selection uses upstream's bundled glob, fnmatch, and getloadavg implementations and disables NLS, Guile, dynamic `load`, `posix_spawn`, and the jobserver. `NO_ARCHIVES=1` and `NO_OUTPUT_SYNC=1` select upstream source-level feature paths because uniOS does not yet provide the required archive scanner, record locking, or output-sync support. These are implementation boundaries, not claims of full GNU Make feature coverage.

The guest scenario runs the real executable through initial build, up-to-date, and changed-input rebuild passes. It checks variable expansion, dependencies, automatic `$<` and `$@`, external `/bin/cp` and `/bin/echo` recipes, exact output files, and that an up-to-date target does not run its recipe again. Explicit timestamps make the checks independent of sleeps and filesystem timestamp resolution. `make=PASS` is a required debug smoke marker and `make=FAIL` fails the boot.

## Upstream curl

`ports/curl/recipe.json` pins unmodified curl 8.24.0 at <https://curl.se/download/curl-8.24.0.tar.xz>, with SHA-256 `fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174`. `tools/port_curl.py` verifies cached and downloaded archives, rejects unsafe archive members, probes the actual sysroot APIs, configures out of tree, and rejects dynamic outputs and upstream-source contamination. Build it with `meson compile -C build/debug ports-curl` or through the combined `ports` alias.

The initial executable is deliberately **HTTP/1.1-only over IPv4**. It has no TLS, HTTPS, IPv6, HTTP/2, HTTP/3, proxy support, or optional third-party library dependencies. The build enables blocking `getaddrinfo` resolution and the real nonblocking socket/poll/select paths; all other protocols are disabled. Output is a static x86-64 `ET_EXEC` with no `PT_INTERP`, `PT_DYNAMIC`, or `DT_NEEDED`. Do not infer HTTPS support from the presence of `/bin/curl`.

Boot images stage `/bin/curl.elf`, `/bin/curl`, and the license under `/usr/share/licenses/curl/`. Deterministic guest checks use the host server in `tools/smoke_net.py`, covering ordinary GET, chunked responses, redirects, POST upload, large downloads, output files, error statuses, and `--write-out`. The HTTP-only executable must reject an `https://` URL rather than silently downgrading it.

## Supported Surface and Porting Limits

The sysroot exports the current native libc surface, including subsets of `stdio.h`, `stdlib.h`, `string.h`, `math.h`, `time.h`, `signal.h`, `pthread.h`, `unistd.h`, descriptor and directory APIs, sockets, and native `uapi/` structures and constants. Clang supplies freestanding compiler headers such as `stddef.h`, `stdint.h`, `stdarg.h`, and `stdbool.h`.

Header presence does not imply complete standard or POSIX behavior. In particular:

- This is a C subset, not a conforming hosted C11 implementation. Many standard facilities are absent, including wide-character and locale support and broad parts of stdio, stdlib, time, and math.
- APIs that resemble POSIX still use the uniOS ABI and the subset documented by their headers. Check function signatures and error behavior instead of assuming Linux or POSIX semantics.
- There is no dynamic loader, shared-library support, `dlfcn.h`, or libdl.
- There is no C++ compiler sysroot, C++ standard library, libgui, or libapp export in this milestone.
- No zlib or other third-party library is supplied by the sysroot itself.
- Compile/link success does not test runtime behavior. Filesystems, processes, threads, networking, display, and audio still require the corresponding uniOS kernel and runtime environment.

`libm.a` and `libpthread.a` are intentionally empty compatibility archives for conventional build-system flags. Math and pthread symbols are provided by `libc.a`; the empty archives do not add APIs.

## Meson

Use the configured cross file from the staged sysroot, not the `.in` template in the source tree:

```sh
meson setup build-unios --cross-file "$SYSROOT/share/meson/unios.ini" --buildtype release
meson compile -C build-unios
```

The cross file selects C11 and static libraries, marks binaries as needing an exe wrapper, and sets the sysroot for dependency lookup. Meson therefore does not run target executables during compiler checks.

## CMake

```sh
cmake -S . -B build-unios \
  -DCMAKE_TOOLCHAIN_FILE="$SYSROOT/share/cmake/unios.cmake" \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-unios
```

The toolchain file selects static C11 compilation, uses static-library try-compiles so compiler detection does not execute target programs, disables shared-library targets, and confines package, header, and library searches to the sysroot. When using `toolchains/unios.cmake` directly from the source tree, also pass `-DUNIOS_SYSROOT=/absolute/path/to/sysroot`.

## Autoconf configure Scripts

Put the prefixed tools on `PATH`, select the site file, and specify both build and host triplets. The explicit, different `--build` and `--host` values keep configure in cross mode instead of trying to execute test programs:

```sh
export PATH="$SYSROOT/bin:$PATH"
export CONFIG_SITE="$SYSROOT/share/autoconf/unios.site"
./configure --build="$(clang -dumpmachine)" --host=x86_64-unios
make
```

The site file records only known target facts: little-endian byte order and the absence of dynamic-loading interfaces. It does not seed unverified POSIX function results. Packages may still need source changes or cache entries based on reviewed uniOS behavior.

## Validation

Run the host-side cross checks after staging:

```sh
python3 tools/check_cross.py --sysroot "$SYSROOT"
# Equivalent Meson target:
meson compile -C build/debug check-cross
```

`tools/check_cross.py` verifies the sysroot layout and real startup object, compiles every exported header independently, checks include and feature-macro isolation, links a C11 probe using memchr and the corrected I/O types, exercises section variants and `COMMON`, inspects ELF headers, and checks negative shared/PIE/libdl/undefined-symbol links. It also builds small Meson, CMake, and Autoconf projects when those host tools are available. An unavailable build system is reported as skipped, never as tested.

The checks inspect target files with `llvm-readelf`; they do not run target binaries on the host. Use the in-tree boot self-tests and QEMU smoke suites for runtime validation.
