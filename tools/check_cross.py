#!/usr/bin/env python3
"""Compile, link, and inspect uniOS cross products without executing them."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


class CheckFailure(RuntimeError):
    pass


def run(
    command: list[str | Path],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    input_text: str | None = None,
    expect_success: bool = True,
) -> subprocess.CompletedProcess[str]:
    printable = [str(part) for part in command]
    result = subprocess.run(
        printable,
        cwd=cwd,
        env=env,
        input=input_text,
        text=True,
        capture_output=True,
        check=False,
    )
    if expect_success and result.returncode != 0:
        raise CheckFailure(
            f"command failed ({result.returncode}): {' '.join(printable)}\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )
    return result


def expect_failure(result: subprocess.CompletedProcess[str], description: str, diagnostic: str | None = None) -> None:
    if result.returncode == 0:
        raise CheckFailure(f"{description} unexpectedly succeeded")
    if diagnostic and diagnostic not in result.stderr:
        raise CheckFailure(
            f"{description} failed without the expected diagnostic {diagnostic!r}:\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )


class CrossChecks:
    def __init__(self, sysroot: Path, work: Path):
        self.sysroot = sysroot.resolve()
        self.work = work
        self.bin = self.sysroot / "bin"
        self.cc = self.bin / "x86_64-unios-cc"
        self.readelf = self.bin / "x86_64-unios-readelf"
        self.probe = work / "direct/probe.elf"
        self.env = os.environ.copy()
        for name in (
            "CPATH",
            "C_INCLUDE_PATH",
            "CPLUS_INCLUDE_PATH",
            "OBJC_INCLUDE_PATH",
            "LIBRARY_PATH",
            "COMPILER_PATH",
            "GCC_EXEC_PREFIX",
            "CCC_OVERRIDE_OPTIONS",
        ):
            self.env.pop(name, None)

    def require_layout(self) -> str:
        required = [
            self.cc,
            self.bin / "x86_64-unios-ar",
            self.bin / "x86_64-unios-ranlib",
            self.bin / "x86_64-unios-strip",
            self.readelf,
            self.sysroot / "lib/crt0.o",
            self.sysroot / "lib/libc.a",
            self.sysroot / "lib/libm.a",
            self.sysroot / "lib/libpthread.a",
            self.sysroot / "lib/user.ld",
            self.sysroot / "share/meson/unios.ini",
            self.sysroot / "share/cmake/unios.cmake",
            self.sysroot / "share/autoconf/unios.site",
        ]
        missing = [str(path) for path in required if not path.is_file()]
        if missing:
            raise CheckFailure("missing sysroot files:\n" + "\n".join(missing))
        if (self.sysroot / "lib/libdl.a").exists() or (self.sysroot / "lib/libdl.so").exists():
            raise CheckFailure("libdl must not be staged: uniOS has no dynamic loader")
        if (self.sysroot / "lib/crt0.o").read_bytes()[:4] != b"\x7fELF":
            raise CheckFailure("lib/crt0.o is not an ELF object")
        crt_header = run([self.readelf, "-h", self.sysroot / "lib/crt0.o"]).stdout
        if not re.search(r"Type:\s+REL\b", crt_header):
            raise CheckFailure("lib/crt0.o is not a relocatable object")
        return "required files present; crt0.o is a real ELF relocatable object; no libdl"

    def check_headers(self) -> str:
        headers = sorted((self.sysroot / "include").rglob("*.h"))
        if not headers:
            raise CheckFailure("no public headers were staged")
        for header in headers:
            relative = header.relative_to(self.sysroot / "include")
            source = f"#include <{relative.as_posix()}>\n"
            run([self.cc, "-fsyntax-only", "-Werror", "-x", "c", "-"], input_text=source)
        return f"{len(headers)} public headers compile independently as C11"

    def check_isolation_and_macros(self) -> str:
        result = run([self.cc, "-v", "-E", "-x", "c", "-"], input_text="")
        lines = result.stderr.splitlines()
        try:
            start = lines.index("#include <...> search starts here:") + 1
            end = lines.index("End of search list.", start)
        except ValueError as exc:
            raise CheckFailure(f"cannot parse Clang include search list:\n{result.stderr}") from exc
        include_paths = [Path(line.strip()).resolve() for line in lines[start:end] if line.strip()]
        resource_result = run([self.cc, "-print-resource-dir"])
        resource_include = Path(resource_result.stdout.strip()).resolve() / "include"
        allowed = {resource_include.resolve(), (self.sysroot / "include").resolve()}
        unexpected = [str(path) for path in include_paths if path not in allowed]
        if unexpected:
            raise CheckFailure("host or unreviewed include paths are active:\n" + "\n".join(unexpected))
        if (self.sysroot / "include").resolve() not in include_paths:
            raise CheckFailure("the staged public include directory is not searched")
        host_header = run(
            [self.cc, "-fsyntax-only", "-x", "c", "-"],
            input_text="#include <linux/version.h>\n",
            expect_success=False,
        )
        expect_failure(host_header, "host Linux header probe", "file not found")

        macros_result = run([self.cc, "-dM", "-E", "-x", "c", "-"], input_text="")
        macros: dict[str, str] = {}
        for line in macros_result.stdout.splitlines():
            match = re.match(r"#define\s+(\S+)(?:\s+(.*))?$", line)
            if match:
                macros[match.group(1)] = match.group(2) or ""
        if macros.get("__unios__") != "1":
            raise CheckFailure("__unios__ is not defined to 1")
        forbidden = (
            "__linux__",
            "__linux",
            "linux",
            "__unix__",
            "__unix",
            "unix",
            "_POSIX_VERSION",
            "_POSIX_C_SOURCE",
            "__POSIX_VISIBLE",
        )
        present = [name for name in forbidden if name in macros]
        if present:
            raise CheckFailure("host or unimplemented feature macros are defined: " + ", ".join(present))
        if macros.get("__STDC_VERSION__") != "201112L" or macros.get("__STDC_HOSTED__") != "0":
            raise CheckFailure("the default language mode is not freestanding C11")
        return "only resource and sysroot headers are searched; host headers and Linux/POSIX macros are absent"

    def write_direct_source(self) -> Path:
        direct = self.work / "direct"
        direct.mkdir(parents=True, exist_ok=True)
        source = direct / "probe.c"
        source.write_text(
            r"""#include <stddef.h>
#include <limits.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

_Static_assert(CHAR_MIN < 0 && CHAR_MAX > 0, "x86-64 char limits must use the signed-char compiler macros");

static ssize_t (*check_read)(int, void *, size_t) = read;
static ssize_t (*check_write)(int, const void *, size_t) = write;
static ssize_t (*check_getrandom)(void *, size_t) = getrandom;
static off_t (*check_lseek)(int, off_t, int) = lseek;
static int data_probe = 7;
static int bss_probe;
int common_probe;

int main(void)
{
    static const unsigned char bytes[] = {1, 2, 0x80, 4};
    void *(*volatile find_byte)(const void *, int, size_t) = memchr;
    bss_probe = data_probe;
    common_probe = 3;
    return (find_byte(bytes, 0x80, sizeof(bytes)) == bytes + 2 && check_read && check_write && check_getrandom &&
            check_lseek && bss_probe == common_probe + 4)
               ? 0
               : 1;
}
""",
            encoding="utf-8",
        )
        return source

    def check_compile_link(self) -> str:
        source = self.write_direct_source()
        result = run(
            [
                self.cc,
                "-fcommon",
                "-ffunction-sections",
                "-fdata-sections",
                "-Wl,-t",
                source,
                "-lm",
                "-lpthread",
                "-o",
                self.probe,
            ]
        )
        for line in result.stdout.splitlines():
            path = Path(line.strip())
            if path.suffix == ".a" and path.resolve().parent != (self.sysroot / "lib").resolve():
                raise CheckFailure(f"link used a non-sysroot archive: {path}")
        self.check_elf(self.probe)
        sections = run([self.readelf, "-S", self.probe]).stdout
        orphaned = [name for name in (".text.main", ".data.data_probe", ".bss.bss_probe") if name in sections]
        if orphaned:
            raise CheckFailure("linker script left section variants unmerged: " + ", ".join(orphaned))
        symbols = run([self.readelf, "-s", self.probe]).stdout
        if not re.search(r"\bcommon_probe$", symbols, re.MULTILINE):
            raise CheckFailure("COMMON storage was not linked into the executable")
        return "C11 probe links memchr, checked I/O types, section variants, COMMON, libm, and libpthread"

    def check_elf(self, executable: Path) -> None:
        header = run([self.readelf, "-h", executable]).stdout
        if not re.search(r"Type:\s+EXEC\b", header):
            raise CheckFailure(f"{executable} is not ET_EXEC:\n{header}")
        programs = run([self.readelf, "-l", executable]).stdout
        if re.search(r"\b(INTERP|DYNAMIC)\b", programs):
            raise CheckFailure(f"{executable} has an interpreter or dynamic segment:\n{programs}")
        dynamic = run([self.readelf, "-d", executable]).stdout
        if "(NEEDED)" in dynamic:
            raise CheckFailure(f"{executable} has shared-library dependencies:\n{dynamic}")

    def check_negative_links(self) -> None:
        source = self.work / "direct/probe.c"
        for index, flag in enumerate(("-shared", "-pie", "-Wl,-pie")):
            result = run(
                [self.cc, flag, source, "-o", self.work / f"direct/unsupported-{index}"],
                expect_success=False,
            )
            expect_failure(result, f"dynamic-link probe {flag}", "unsupported")
        dynamic_loader = run(
            [self.cc, "-Wl,--dynamic-linker=/lib/ld.so", source, "-o", self.work / "direct/loader"],
            expect_success=False,
        )
        expect_failure(dynamic_loader, "dynamic-loader probe", "no dynamic loader")
        no_dl = run(
            [self.cc, source, "-ldl", "-o", self.work / "direct/with-dl"],
            expect_success=False,
        )
        expect_failure(no_dl, "libdl link probe", "libdl is unavailable")
        undefined = self.work / "direct/undefined.c"
        undefined.write_text("int missing(void); int main(void) { return missing(); }\n", encoding="utf-8")
        missing = run(
            [self.cc, undefined, "-o", self.work / "direct/undefined"],
            expect_success=False,
        )
        expect_failure(missing, "undefined-symbol link probe", "undefined symbol")

    def check_negative(self) -> str:
        self.check_negative_links()
        return "-shared, PIE, PT_INTERP, libdl, and undefined-symbol links all fail"

    def integration_source(self, directory: Path) -> None:
        directory.mkdir(parents=True, exist_ok=True)
        (directory / "main.c").write_text(
            r"""#include <math.h>
#include <pthread.h>
#include <string.h>

int main(void)
{
    static const char text[] = "uniOS";
    volatile double value = 4.0;
    return memchr(text, 'O', sizeof(text)) && sqrt(value) == 2.0 && pthread_self() != 0 ? 0 : 1;
}
""",
            encoding="utf-8",
        )

    def check_meson(self) -> str:
        meson = shutil.which("meson")
        if not meson:
            return "SKIP: meson is not installed"
        source = self.work / "meson-source"
        build = self.work / "meson-build"
        self.integration_source(source)
        (source / "meson.build").write_text(
            """project('unios-cross-probe', 'c')
cc = meson.get_compiler('c')
m = cc.find_library('m', required : true)
pthread = cc.find_library('pthread', required : true)
dl = cc.find_library('dl', required : false)
assert(not dl.found(), 'libdl must not be available')
executable('probe', 'main.c', dependencies : [m, pthread])
""",
            encoding="utf-8",
        )
        run(
            [
                meson,
                "setup",
                build,
                source,
                "--cross-file",
                self.sysroot / "share/meson/unios.ini",
                "--buildtype",
                "release",
            ],
            env=self.env,
        )
        run([meson, "compile", "-C", build], env=self.env)
        self.check_elf(build / "probe")
        return "Meson configured, linked, found libm/libpthread, rejected libdl, and produced static ET_EXEC"

    def check_cmake(self) -> str:
        cmake = shutil.which("cmake")
        if not cmake:
            return "SKIP: cmake is not installed"
        source = self.work / "cmake-source"
        build = self.work / "cmake-build"
        self.integration_source(source)
        (source / "CMakeLists.txt").write_text(
            """cmake_minimum_required(VERSION 3.16)
project(unios_cross_probe C)
add_executable(probe main.c)
target_link_libraries(probe PRIVATE m pthread)
""",
            encoding="utf-8",
        )
        run(
            [
                cmake,
                "-S",
                source,
                "-B",
                build,
                f"-DCMAKE_TOOLCHAIN_FILE={self.sysroot / 'share/cmake/unios.cmake'}",
                "-DCMAKE_BUILD_TYPE=Release",
            ],
            env=self.env,
        )
        run([cmake, "--build", build], env=self.env)
        executable = build / "probe"
        if not executable.is_file():
            candidates = list(build.rglob("probe*.elf")) + list(build.rglob("probe"))
            if len(candidates) != 1:
                raise CheckFailure("cannot locate the CMake probe executable")
            executable = candidates[0]
        self.check_elf(executable)
        return "CMake configured, linked, and produced static ET_EXEC"

    def check_configure(self) -> str:
        tools = {name: shutil.which(name) for name in ("autoconf", "make", "sh")}
        missing = [name for name, path in tools.items() if not path]
        if missing:
            return "SKIP: missing " + ", ".join(missing)
        source = self.work / "configure-source"
        build = self.work / "configure-build"
        self.integration_source(source)
        (source / "configure.ac").write_text(
            """AC_INIT([unios-cross-probe], [1.0])
AC_CONFIG_SRCDIR([main.c])
AC_PROG_CC
AC_PROG_AR
AC_PROG_RANLIB
AC_CHECK_HEADERS([stdio.h string.h unistd.h dlfcn.h])
AC_CHECK_FUNCS([memchr])
AC_CHECK_LIB([m], [sqrt], [], [AC_MSG_FAILURE([sqrt is unavailable])])
AC_CHECK_LIB([pthread], [pthread_create], [], [AC_MSG_FAILURE([pthread_create is unavailable])])
AC_CHECK_LIB([dl], [dlopen], [], [])
AC_CONFIG_FILES([Makefile])
AC_OUTPUT
""",
            encoding="utf-8",
        )
        (source / "Makefile.in").write_text(
            """CC = @CC@
VPATH = @srcdir@
CFLAGS = @CFLAGS@
LDFLAGS = @LDFLAGS@
LIBS = @LIBS@

all: probe

probe: main.o
\t$(CC) $(LDFLAGS) -o $@ main.o $(LIBS)

main.o: main.c
\t$(CC) $(CFLAGS) -c -o $@ $<

clean:
\trm -f main.o probe
""",
            encoding="utf-8",
        )
        run([tools["autoconf"]], cwd=source, env=self.env)
        build.mkdir()
        host = run([os.environ.get("UNIOS_CLANG", "clang"), "-dumpmachine"], env=self.env).stdout.strip()
        configure_env = self.env.copy()
        configure_env.update(
            {
                "CONFIG_SITE": str(self.sysroot / "share/autoconf/unios.site"),
                "CC": str(self.cc),
                "AR": str(self.bin / "x86_64-unios-ar"),
                "RANLIB": str(self.bin / "x86_64-unios-ranlib"),
                "STRIP": str(self.bin / "x86_64-unios-strip"),
            }
        )
        configured = run(
            [tools["sh"], source / "configure", f"--build={host}", "--host=x86_64-unios"],
            cwd=build,
            env=configure_env,
        )
        if "checking whether we are cross compiling... yes" not in configured.stdout:
            raise CheckFailure("Autoconf did not stay in cross-compilation mode:\n" + configured.stdout)
        run([tools["make"]], cwd=build, env=configure_env)
        self.check_elf(build / "probe")
        return "Autoconf configure stayed cross-only, config.site was honored, and make linked static ET_EXEC"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sysroot", required=True, help="Staged uniOS sysroot.")
    parser.add_argument("--work-dir", help="Parent for temporary check products (removed on completion).")
    args = parser.parse_args()
    parent = Path(args.work_dir) if args.work_dir else None
    if parent:
        parent.mkdir(parents=True, exist_ok=True)
    failures = 0
    skips = 0
    with tempfile.TemporaryDirectory(prefix="unios-cross-", dir=parent) as temporary:
        checks = CrossChecks(Path(args.sysroot), Path(temporary))
        tests = (
            ("sysroot layout", checks.require_layout),
            ("public headers", checks.check_headers),
            ("include and feature isolation", checks.check_isolation_and_macros),
            ("direct compile and link", checks.check_compile_link),
            ("negative compile and link probes", checks.check_negative),
            ("Meson integration", checks.check_meson),
            ("CMake integration", checks.check_cmake),
            ("configure integration", checks.check_configure),
        )
        for name, test in tests:
            try:
                detail = test()
                if detail.startswith("SKIP:"):
                    skips += 1
                    print(f"SKIP: {name}: {detail[5:].strip()}")
                else:
                    print(f"PASS: {name}: {detail}")
            except (CheckFailure, OSError) as exc:
                failures += 1
                print(f"FAIL: {name}: {exc}", file=sys.stderr)
    print(f"cross-check summary: {len(tests) - failures - skips} passed, {skips} skipped, {failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
