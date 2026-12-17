#!/usr/bin/env python3
"""Cross-build the pinned upstream dash release without running target code."""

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
    result = subprocess.run([str(part) for part in command], text=True, capture_output=True, check=False)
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
        print(f"dash-port: using verified cached archive {archive}")
        return archive

    archive.parent.mkdir(parents=True, exist_ok=True)
    temporary = archive.with_suffix(archive.suffix + ".tmp")
    temporary.unlink(missing_ok=True)
    print(f"dash-port: fetching {recipe['url']}")
    try:
        with urllib.request.urlopen(recipe["url"], timeout=60) as response, temporary.open("wb") as output:
            shutil.copyfileobj(response, output)
    except Exception:
        temporary.unlink(missing_ok=True)
        raise
    actual = sha256(temporary)
    if actual != expected:
        temporary.unlink(missing_ok=True)
        raise PortError(f"downloaded archive hash mismatch: got {actual}, expected {expected}")
    temporary.replace(archive)
    print(f"dash-port: verified SHA-256 {actual}")
    return archive


def extract_archive(archive: Path, work: Path, version: str) -> Path:
    destination = work / "upstream"
    shutil.rmtree(destination, ignore_errors=True)
    destination.mkdir(parents=True)
    with tarfile.open(archive, "r:gz") as tar:
        for member in tar.getmembers():
            path = PurePosixPath(member.name)
            if path.is_absolute() or ".." in path.parts:
                raise PortError(f"unsafe archive path: {member.name}")
            if not member.isfile() and not member.isdir():
                raise PortError(f"unsupported archive member type: {member.name}")
        tar.extractall(destination)
    source = destination / f"dash-{version}"
    if not (source / "configure").is_file() or not (source / "src/main.c").is_file() or not (source / "COPYING").is_file():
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
    ):
        env.pop(name, None)
    env["PATH"] = str(sysroot / "bin") + os.pathsep + env.get("PATH", "")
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
    if re.search(r"\b(INTERP|DYNAMIC)\b", programs):
        raise PortError(f"dynamic segment in static executable: {executable}\n{programs}")
    dynamic = capture([readelf, "-d", executable])
    if "(NEEDED)" in dynamic:
        raise PortError(f"shared-library dependency in static executable: {executable}\n{dynamic}")


def verify_configure(build: Path, output: Path) -> None:
    log = output.read_text(encoding="utf-8")
    required = [
        "checking whether we are cross compiling... yes",
        "checking for inttypes.h... yes",
        "checking alloca.h usability... yes",
        "checking alloca.h presence... yes",
        "checking for alloca.h... yes",
        "checking whether isblank is declared... yes",
        "checking whether PRIdMAX is declared... yes",
        "checking for faccessat... yes",
        "checking for isalpha... yes",
        "checking for strsignal... yes",
        "checking for strtod... yes",
        "checking for sysconf... yes",
        "checking for signal... yes",
        "checking for stat::st_mtim... yes",
        "checking for getpwnam... yes",
        "checking for getrlimit... no",
    ]
    missing = [marker for marker in required if marker not in log]
    if missing:
        raise PortError("configure did not prove the required cross-only feature path: " + "; ".join(missing))

    config = (build / "config.h").read_text(encoding="utf-8")
    for name in ("HAVE_FACCESSAT", "HAVE_GETPWNAM", "HAVE_ISALPHA", "HAVE_STRSIGNAL", "HAVE_STRTOD", "HAVE_SYSCONF"):
        if not re.search(rf"^#define {name} 1$", config, re.MULTILINE):
            raise PortError(f"configure did not enable required implementation {name}")
    for name in ("HAVE_FNMATCH", "HAVE_GLOB", "HAVE_GETRLIMIT"):
        if re.search(rf"^#define {name} 1$", config, re.MULTILINE):
            raise PortError(f"configure unexpectedly enabled unavailable implementation {name}")
    if not re.search(r"^#define SMALL 1$", config, re.MULTILINE):
        raise PortError("configure did not select the no-libedit build")


def build_dash(source: Path, sysroot: Path, work: Path) -> Path:
    build = work / "build"
    shutil.rmtree(build, ignore_errors=True)
    build.mkdir(parents=True)
    env = clean_environment(sysroot)
    env.update(
        {
            "CONFIG_SITE": str(sysroot / "share/autoconf/unios.site"),
            "CC": str(sysroot / "bin/x86_64-unios-cc"),
            "CC_FOR_BUILD": os.environ.get("UNIOS_BUILD_CC", "cc"),
            "AR": str(sysroot / "bin/x86_64-unios-ar"),
            "RANLIB": str(sysroot / "bin/x86_64-unios-ranlib"),
            "NM": str(sysroot / "bin/x86_64-unios-nm"),
            "STRIP": str(sysroot / "bin/x86_64-unios-strip"),
            "CFLAGS": "-O2 -ffunction-sections -fdata-sections",
            "LDFLAGS": "-static -Wl,--fatal-warnings -Wl,--gc-sections",
        }
    )
    host = capture([os.environ.get("UNIOS_CLANG", "clang"), "-dumpmachine"]).strip()
    if not host or host == "x86_64-unios":
        raise PortError(f"invalid native build triplet: {host!r}")
    configure_output = build / "configure-output.log"
    run_configure(
        [
            os.environ.get("UNIOS_SH", "sh"),
            source / "configure",
            f"--build={host}",
            "--host=x86_64-unios",
            "--enable-static",
            "--disable-fnmatch",
            "--disable-glob",
            "--without-libedit",
        ],
        cwd=build,
        env=env,
        log=configure_output,
    )
    verify_configure(build, configure_output)
    run([os.environ.get("UNIOS_MAKE", "make"), f"-j{min(os.cpu_count() or 1, 8)}"], cwd=build, env=env)
    executable = build / "src/dash"
    verify_executable(sysroot, executable)
    print("dash-port: upstream configure backend PASS (cross-only probes, internal globbing, static ET_EXEC)")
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
        if recipe["name"] != "dash" or recipe["version"] != "0.5.12":
            raise PortError("this driver is pinned to the upstream dash 0.5.12 release")
        sysroot = args.sysroot.resolve()
        work = args.work_dir.resolve()
        archive = fetch_archive(recipe, work)
        source = extract_archive(archive, work, recipe["version"])
        executable = build_dash(source, sysroot, work)
        copy_output(executable, args.executable)
        copy_output(source / "COPYING", args.license)
        verify_executable(sysroot, args.executable)
        print(f"dash-port: {recipe['name']} {recipe['version']} ready; upstream SHA-256 {recipe['sha256']}")
    except (KeyError, OSError, PortError, subprocess.SubprocessError, tarfile.TarError) as exc:
        print(f"dash-port: FAIL: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
