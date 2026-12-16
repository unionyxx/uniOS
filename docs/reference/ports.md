# Porting Static C Software

uniOS provides a small static C11 sysroot for native x86-64 programs. It is a starting point for ports, not a POSIX compatibility layer or a complete ISO C implementation. The in-tree graphical C++ applications use separate libraries and are outside this sysroot's scope.

There is no third-party recipe collection or zlib port yet.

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
