#!/usr/bin/env python3
"""Cross-build the pinned upstream GNU Make release without running target code."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request


NAME = "make"
VERSION = "4.4.1"
ARCHIVE = "make-4.4.1.tar.gz"
URL = "https://ftp.gnu.org/gnu/make/make-4.4.1.tar.gz"
SHA256 = "dd16fb1d67bfab79a72f5e8390735c49e3e8e70b4945a15ab1f81ddb78658fb3"
# GNU Make 4.4.1's config.sub does not know uniOS.  This canonical generic
# freestanding triplet keeps the host distinct from the native build machine;
# the uniOS compiler wrapper still selects the actual target and sysroot.
HOST = "x86_64-unknown-none"
CPPFLAGS = "-DNO_ARCHIVES=1 -DNO_OUTPUT_SYNC=1 -DPOSIX=1"
# GNU Make has no C++ sources.  Override the compiler wrapper's C11 default
# and keep AC_PROG_CXX's unnecessary probes syntax-only, with no C++ link.
CXXFLAGS = "-std=c++11 -fsyntax-only"


class PortError(RuntimeError):
    pass


def printable(command: list[str | Path]) -> str:
    return " ".join(str(part) for part in command)


def arguments(command: list[str | Path]) -> list[str]:
    return [str(part) for part in command]


def run(command: list[str | Path], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    print("+ " + printable(command), flush=True)
    result = subprocess.run(arguments(command), cwd=cwd, env=env, check=False)
    if result.returncode != 0:
        raise PortError(f"command failed ({result.returncode}): {printable(command)}")


def capture(command: list[str | Path]) -> str:
    result = subprocess.run(arguments(command), text=True, capture_output=True, check=False)
    if result.returncode != 0:
        raise PortError(f"inspection command failed: {printable(command)}\n{result.stderr}")
    return result.stdout


def run_configure(command: list[str | Path], *, cwd: Path, env: dict[str, str], log: Path) -> None:
    print("+ " + printable(command), flush=True)
    result = subprocess.run(arguments(command), cwd=cwd, env=env, text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, check=False)
    log.write_text(result.stdout, encoding="utf-8")
    print(result.stdout, end="", flush=True)
    if result.returncode != 0:
        raise PortError(f"configure failed ({result.returncode}); see {log}")


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def fetch_archive(recipe: dict, work: Path) -> Path:
    archive = work / "downloads" / recipe["archive"]
    expected = recipe["sha256"]
    if archive.is_file():
        actual = sha256(archive)
        if actual != expected:
            raise PortError(f"cached archive hash mismatch: {archive}: got {actual}, expected {expected}")
        print(f"make-port: using verified cached archive {archive}")
        return archive

    archive.parent.mkdir(parents=True, exist_ok=True)
    temporary = archive.with_suffix(archive.suffix + ".tmp")
    temporary.unlink(missing_ok=True)
    print(f"make-port: fetching {recipe['url']}")
    try:
        with urllib.request.urlopen(recipe["url"], timeout=60) as response, temporary.open("xb") as output:
            shutil.copyfileobj(response, output)
    except Exception:
        temporary.unlink(missing_ok=True)
        raise
    actual = sha256(temporary)
    if actual != expected:
        temporary.unlink(missing_ok=True)
        raise PortError(f"downloaded archive hash mismatch: got {actual}, expected {expected}")
    temporary.replace(archive)
    print(f"make-port: verified SHA-256 {actual}")
    return archive


def extract_archive(archive: Path, work: Path, version: str) -> Path:
    destination = work / "upstream"
    shutil.rmtree(destination, ignore_errors=True)
    destination.mkdir(parents=True)
    root = f"make-{version}"
    with tarfile.open(archive, "r:gz") as tar:
        members = tar.getmembers()
        if not members:
            raise PortError("upstream archive is empty")
        for member in members:
            path = PurePosixPath(member.name)
            if path.is_absolute() or ".." in path.parts or not path.parts or path.parts[0] != root:
                raise PortError(f"unsafe or unexpected archive path: {member.name}")
            if not member.isfile() and not member.isdir():
                raise PortError(f"unsupported archive member type: {member.name}")
        tar.extractall(destination, filter="data")
    source = destination / root
    expected = (
        "configure",
        "src/main.c",
        "COPYING",
        "lib/glob.c",
        "lib/fnmatch.c",
        "lib/getloadavg.c",
        "build-aux/config.sub",
    )
    if any(not (source / name).is_file() for name in expected):
        raise PortError(f"archive did not produce the expected upstream release tree: {source}")
    return source


def clean_environment(sysroot: Path) -> dict[str, str]:
    env = os.environ.copy()
    for name in (
        "CPATH",
        "C_INCLUDE_PATH",
        "CPLUS_INCLUDE_PATH",
        "OBJC_INCLUDE_PATH",
        "LIBRARY_PATH",
        "COMPILER_PATH",
        "GCC_EXEC_PREFIX",
        "CCC_OVERRIDE_OPTIONS",
        "MAKE",
        "MAKEFLAGS",
        "GNUMAKEFLAGS",
        "MFLAGS",
        "MAKELEVEL",
    ):
        env.pop(name, None)
    # Probe results must come from this cross compile, not from a caller's
    # Autoconf cache or a fabricated config.site environment.
    for name in list(env):
        if name.startswith(("ac_cv_", "am_cv_", "gl_cv_", "gt_cv_", "make_cv_")):
            env.pop(name)
    env["PATH"] = str(sysroot / "bin") + os.pathsep + env.get("PATH", "")
    env["LC_ALL"] = "C"
    return env


def verify_executable(sysroot: Path, executable: Path) -> None:
    if executable.read_bytes()[:4] != b"\x7fELF":
        raise PortError(f"not an ELF executable: {executable}")
    readelf = sysroot / "bin/x86_64-unios-readelf"
    header = capture([readelf, "-h", executable])
    if not re.search(r"Class:\s+ELF64", header) or not re.search(r"Type:\s+EXEC\b", header):
        raise PortError(f"not a 64-bit ET_EXEC executable: {executable}\n{header}")
    if not re.search(r"Machine:\s+Advanced Micro Devices X86-64", header):
        raise PortError(f"wrong executable architecture: {executable}\n{header}")
    programs = capture([readelf, "-l", executable])
    if re.search(r"^\s*(INTERP|DYNAMIC)\b", programs, re.MULTILINE):
        raise PortError(f"PT_INTERP or PT_DYNAMIC in static executable: {executable}\n{programs}")
    dynamic = capture([readelf, "-d", executable])
    if re.search(r"\(NEEDED\)", dynamic):
        raise PortError(f"DT_NEEDED in static executable: {executable}\n{dynamic}")


def require_defines(config: str, names: tuple[str, ...]) -> None:
    missing = [name for name in names if not re.search(rf"^#define {name} 1$", config, re.MULTILINE)]
    if missing:
        raise PortError("configure did not enable required outcomes: " + ", ".join(missing))


def reject_defines(config: str, names: tuple[str, ...]) -> None:
    enabled = [name for name in names if re.search(rf"^#define {name}(?:\s|$)", config, re.MULTILINE)]
    if enabled:
        raise PortError("configure unexpectedly enabled disabled outcomes: " + ", ".join(enabled))


def makefile_assignment(makefile: str, name: str) -> str:
    match = re.search(rf"^{re.escape(name)} =(.*)$", makefile, re.MULTILINE)
    if match is None:
        raise PortError(f"generated Makefile has no {name} assignment")
    return match.group(1).strip()


def verify_configure(build: Path, output: Path, build_triplet: str) -> None:
    log = output.read_text(encoding="utf-8")
    required = [
        "checking whether we are cross compiling... yes",
        f"checking build system type... {build_triplet}",
        f"checking host system type... {HOST}",
        "checking for getloadavg... no",
        "checking whether getloadavg is declared... no",
        "checking if system libc has working GNU glob... no",
        "checking whether to use high resolution file timestamps... yes",
        "checking for library containing clock_gettime... none required",
        "checking for standard gettimeofday... no (cross-compiling)",
        "checking for working fork... cross",
        "checking for pipe... yes",
        "checking for sigaction... yes",
        "checking for waitpid... yes",
    ]
    missing = [marker for marker in required if marker not in log]
    if missing:
        raise PortError("configure did not prove the required cross-only feature path: " + "; ".join(missing))

    config = (build / "src/config.h").read_text(encoding="utf-8")
    require_defines(
        config,
        (
            "FILE_TIMESTAMP_HI_RES",
            "HAVE_ALLOCA",
            "HAVE_ALLOCA_H",
            "HAVE_CLOCK_GETTIME",
            "HAVE_DUP",
            "HAVE_DUP2",
            "HAVE_FORK",
            "HAVE_GETCWD",
            "HAVE_MKSTEMP",
            "HAVE_PIPE",
            "HAVE_SA_RESTART",
            "HAVE_SIGACTION",
            "HAVE_STRDUP",
            "HAVE_STRERROR",
            "HAVE_STRSIGNAL",
            "HAVE_STRTOLL",
            "HAVE_SYS_WAIT_H",
            "HAVE_UMASK",
            "HAVE_WAITPID",
            "HAVE_WORKING_FORK",
            "MK_CONFIGURE",
        ),
    )
    reject_defines(
        config,
        ("ENABLE_NLS", "HAVE_GETTIMEOFDAY", "HAVE_GUILE", "MAKE_JOBSERVER", "MAKE_LOAD", "USE_POSIX_SPAWN"),
    )
    if not re.search(r"^#define HAVE_DECL_GETLOADAVG 0$", config, re.MULTILINE):
        raise PortError("configure did not select the bundled getloadavg implementation")
    if not re.search(rf'^#define MAKE_HOST "{re.escape(HOST)}"$', config, re.MULTILINE):
        raise PortError("configure recorded the wrong host triplet")

    makefile = (build / "Makefile").read_text(encoding="utf-8")
    cppflags = makefile_assignment(makefile, "CPPFLAGS").split()
    for flag in CPPFLAGS.split():
        if flag not in cppflags:
            raise PortError(f"generated Makefile omitted required feature flag {flag}")
    if makefile_assignment(makefile, "CXXFLAGS") != CXXFLAGS:
        raise PortError("C++ probes were not restricted to compile-only syntax checks")
    if makefile_assignment(makefile, "USE_SYSTEM_GLOB") != "no":
        raise PortError("configure did not select bundled glob and fnmatch")
    if makefile_assignment(makefile, "GETLOADAVG_LIBS"):
        raise PortError("configure selected an external getloadavg library")


def verify_bundled_library(sysroot: Path, build: Path) -> None:
    archive = build / "lib/libgnu.a"
    members = set(capture([sysroot / "bin/x86_64-unios-ar", "t", archive]).splitlines())
    expected = {"libgnu_a-getloadavg.o", "libgnu_a-fnmatch.o", "libgnu_a-glob.o"}
    if not expected.issubset(members):
        raise PortError(f"libgnu.a omitted bundled implementations: expected {sorted(expected)}, got {sorted(members)}")
    symbols = capture([sysroot / "bin/x86_64-unios-nm", "--defined-only", archive])
    for symbol in ("getloadavg", "fnmatch", "glob"):
        if not re.search(rf"\bT {symbol}$", symbols, re.MULTILINE):
            raise PortError(f"libgnu.a does not define bundled {symbol}")


def build_make(source: Path, sysroot: Path, work: Path) -> Path:
    build = work / "build"
    shutil.rmtree(build, ignore_errors=True)
    build.mkdir(parents=True)
    env = clean_environment(sysroot)
    compiler = sysroot / "bin/x86_64-unios-cc"
    env.update(
        {
            "CONFIG_SITE": str(sysroot / "share/autoconf/unios.site"),
            "CC": str(compiler),
            "CXX": str(compiler),
            "AR": str(sysroot / "bin/x86_64-unios-ar"),
            "RANLIB": str(sysroot / "bin/x86_64-unios-ranlib"),
            "NM": str(sysroot / "bin/x86_64-unios-nm"),
            "STRIP": str(sysroot / "bin/x86_64-unios-strip"),
            "CFLAGS": "-O2 -ffunction-sections -fdata-sections",
            "CPPFLAGS": CPPFLAGS,
            "CXXFLAGS": CXXFLAGS,
            "LDFLAGS": "-static -Wl,--fatal-warnings -Wl,--gc-sections",
        }
    )
    build_triplet = capture([os.environ.get("UNIOS_CLANG", "clang"), "-dumpmachine"]).strip()
    if not build_triplet or build_triplet == HOST:
        raise PortError(f"invalid native build triplet: {build_triplet!r}")
    configure_output = build / "configure-output.log"
    run_configure(
        [
            os.environ.get("UNIOS_SH", "sh"),
            source / "configure",
            f"--build={build_triplet}",
            f"--host={HOST}",
            "--disable-dependency-tracking",
            "--disable-nls",
            "--without-guile",
            "--disable-load",
            "--disable-posix-spawn",
            "--disable-job-server",
        ],
        cwd=build,
        env=env,
        log=configure_output,
    )
    verify_configure(build, configure_output, build_triplet)
    run([os.environ.get("UNIOS_MAKE", "make"), "-j1"], cwd=build, env=env)
    executable = build / "make"
    verify_bundled_library(sysroot, build)
    verify_executable(sysroot, executable)
    for generated in ("Makefile", "src/config.h", "lib/fnmatch.h", "lib/glob.h", "lib/alloca.h"):
        if (source / generated).exists():
            raise PortError(f"out-of-tree build contaminated the upstream source with {generated}")
    print("make-port: upstream configure backend PASS (sequential cross build, bundled gnulib, static ET_EXEC)")
    return executable


def copy_output(source: Path, destination: Path) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--recipe", type=Path, required=True)
    parser.add_argument("--sysroot", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--executable", type=Path, required=True)
    parser.add_argument("--license", type=Path, required=True)
    args = parser.parse_args()

    try:
        recipe = json.loads(args.recipe.read_text(encoding="utf-8"))
        expected = {"name": NAME, "version": VERSION, "archive": ARCHIVE, "url": URL, "sha256": SHA256}
        if any(recipe.get(name) != value for name, value in expected.items()):
            raise PortError("this driver is pinned to the verified upstream GNU Make 4.4.1 release")
        sysroot = args.sysroot.resolve()
        work = args.work_dir.resolve()
        archive = fetch_archive(recipe, work)
        source = extract_archive(archive, work, recipe["version"])
        executable = build_make(source, sysroot, work)
        copy_output(executable, args.executable)
        copy_output(source / "COPYING", args.license)
        verify_executable(sysroot, args.executable)
        print(f"make-port: {recipe['name']} {recipe['version']} ready; upstream SHA-256 {recipe['sha256']}")
    except (KeyError, OSError, PortError, subprocess.SubprocessError, tarfile.TarError) as exc:
        print(f"make-port: FAIL: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
