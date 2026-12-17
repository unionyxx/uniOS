#!/usr/bin/env python3
"""Clang driver for the static uniOS C11 sysroot."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys

TARGET = "x86_64-unknown-none-elf"
DRIVER = "unios-cc"
HOST_ENV = (
    "CPATH",
    "C_INCLUDE_PATH",
    "CPLUS_INCLUDE_PATH",
    "OBJC_INCLUDE_PATH",
    "LIBRARY_PATH",
    "COMPILER_PATH",
    "GCC_EXEC_PREFIX",
    "CCC_OVERRIDE_OPTIONS",
)


def fail(message: str) -> int:
    print(f"{DRIVER}: {message}", file=sys.stderr)
    return 2


def find_sysroot() -> Path | None:
    configured = os.environ.get("UNIOS_SYSROOT")
    if configured:
        return Path(configured).expanduser().resolve()
    script = Path(__file__).resolve()
    if script.parent.name == "bin":
        return script.parent.parent
    return None


def reject_dynamic_linking(args: list[str]) -> str | None:
    unsupported = {
        "-shared",
        "--shared",
        "-pie",
        "--pie",
        "-static-pie",
        "-fpie",
        "-fPIE",
    }
    for index, arg in enumerate(args):
        if arg == "-ldl" or arg.startswith("-l:libdl."):
            return "libdl is unavailable: uniOS has no dynamic loader"
        if arg in unsupported:
            return f"{arg} is unsupported: uniOS currently links only static ET_EXEC executables"
        if arg == "-Xlinker" and index + 1 < len(args) and args[index + 1] in {
            "-pie",
            "--pie",
            "-shared",
            "--shared",
            "--dynamic-linker",
            "-dynamic-linker",
        }:
            return f"-Xlinker {args[index + 1]} is unsupported: uniOS executables have no dynamic loader"
        if arg.startswith("-Wl,"):
            linker_args = arg[4:].split(",")
            for linker_index, linker_arg in enumerate(linker_args):
                if linker_arg in {"-pie", "--pie", "-shared", "--shared"}:
                    return f"{arg} is unsupported: uniOS currently links only static ET_EXEC executables"
                if linker_arg in {"--dynamic-linker", "-dynamic-linker"} or linker_arg.startswith(
                    ("--dynamic-linker=", "-dynamic-linker=")
                ):
                    return f"{arg} is unsupported: uniOS executables have no dynamic loader"
                if linker_arg in {"-I", "-i"} and linker_index + 1 < len(linker_args):
                    return f"{arg} is unsupported: uniOS executables have no dynamic loader"
    return None


def fixed_sysroot_args(args: list[str], sysroot: Path) -> tuple[list[str] | None, str | None]:
    """Accept an identical CMake --sysroot, but never select another sysroot."""
    filtered: list[str] = []
    index = 0
    while index < len(args):
        arg = args[index]
        value: str | None = None
        if arg == "--sysroot":
            if index + 1 >= len(args):
                return None, "--sysroot requires a path"
            value = args[index + 1]
            index += 1
        elif arg.startswith("--sysroot="):
            value = arg.split("=", 1)[1]
        if value is None:
            filtered.append(arg)
        elif not value or Path(value).expanduser().resolve() != sysroot:
            return None, f"the compiler sysroot is fixed at {sysroot}; got {value!r}"
        index += 1
    return filtered, None


def is_link(args: list[str]) -> bool:
    if not args:
        return False
    no_link = {
        "-c",
        "-S",
        "-E",
        "-fsyntax-only",
        "-M",
        "-MM",
        "--version",
        "-dumpversion",
        "-print-resource-dir",
        "-print-search-dirs",
    }
    if any(arg in no_link or arg.startswith(("-print-file-name=", "-print-prog-name=")) for arg in args):
        return False
    return True


def clean_environment() -> dict[str, str]:
    env = os.environ.copy()
    for name in HOST_ENV:
        env.pop(name, None)
    return env


def main() -> int:
    sysroot = find_sysroot()
    if sysroot is None:
        return fail("stage this wrapper in <sysroot>/bin or set UNIOS_SYSROOT")
    if not (sysroot / "include").is_dir() or not (sysroot / "lib" / "libc.a").is_file():
        return fail(f"incomplete uniOS sysroot: {sysroot}")

    args = sys.argv[1:]
    if "--print-sysroot" in args:
        print(sysroot)
        return 0
    if "-dumpmachine" in args:
        print(TARGET)
        return 0

    error = reject_dynamic_linking(args)
    if error:
        return fail(error)
    args, error = fixed_sysroot_args(args, sysroot)
    if error:
        return fail(error)
    assert args is not None

    clang_name = os.environ.get("UNIOS_CLANG", "clang")
    clang = shutil.which(clang_name)
    if clang is None:
        return fail(f"Clang executable not found: {clang_name}")
    env = clean_environment()
    resource = subprocess.run(
        [clang, "-print-resource-dir"],
        check=False,
        capture_output=True,
        text=True,
        env=env,
    )
    resource_dir = Path(resource.stdout.strip())
    if resource.returncode != 0 or not (resource_dir / "include").is_dir():
        detail = resource.stderr.strip()
        return fail(f"cannot locate Clang resource headers{f': {detail}' if detail else ''}")

    common = [
        f"--target={TARGET}",
        f"--sysroot={sysroot}",
        "-D__unios__=1",
        "-U__linux__",
        "-U__linux",
        "-Ulinux",
        "-U__unix__",
        "-U__unix",
        "-Uunix",
        "-ffreestanding",
        "-fno-stack-protector",
        "-fno-pie",
        "-mno-red-zone",
        "-fcf-protection=none",
        "-nostdinc",
        "-isystem",
        str(sysroot / "include"),
        "-isystem",
        str(resource_dir / "include"),
    ]
    if not any(arg.startswith("-std=") for arg in args):
        common.append("-std=c11")

    command = [clang, *common]
    if is_link(args):
        command += [
            "-fuse-ld=lld",
            "-static",
            "-nostdlib",
            f"-Wl,-T,{sysroot / 'lib' / 'user.ld'}",
            "-Wl,-z,noexecstack",
            str(sysroot / "lib" / "crt0.o"),
            *args,
            f"-L{sysroot / 'lib'}",
            "-lc",
        ]
    else:
        command += args

    try:
        os.execvpe(clang, command, env)
    except OSError as exc:
        return fail(f"cannot execute {clang}: {exc}")
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
