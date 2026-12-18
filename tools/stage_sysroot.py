#!/usr/bin/env python3
"""Stage the reviewed public headers and static C runtime for uniOS ports."""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

# Public C and UAPI headers only. Kernel internals, C++ helpers, and app-local
# interfaces deliberately do not become sysroot interfaces by directory glob.
PUBLIC_HEADERS = (
    "include/dirent.h",
    "include/elf.h",
    "include/errno.h",
    "include/fcntl.h",
    "include/netdb.h",
    "include/utime.h",
    "include/poll.h",
    "include/sys/auxv.h",
    "include/sys/epoll.h",
    "include/sys/ioctl.h",
    "include/sys/mman.h",
    "include/sys/param.h",
    "include/sys/resource.h",
    "include/sys/socket.h",
    "include/sys/stat.h",
    "include/sys/time.h",
    "include/sys/times.h",
    "include/sys/types.h",
    "include/sys/uio.h",
    "include/sys/un.h",
    "include/sys/wait.h",
    "include/uapi/auxv.h",
    "include/uapi/dirent.h",
    "include/uapi/display.h",
    "include/uapi/elf.h",
    "include/uapi/errno.h",
    "include/uapi/event.h",
    "include/uapi/fcntl.h",
    "include/uapi/fs.h",
    "include/uapi/gui.h",
    "include/uapi/input.h",
    "include/uapi/ioctl.h",
    "include/uapi/poll.h",
    "include/uapi/signal.h",
    "include/uapi/socket.h",
    "include/uapi/sound.h",
    "include/uapi/stat.h",
    "include/uapi/syscalls.h",
    "include/uapi/syscalls_ext.h",
    "include/uapi/sysinfo.h",
    "include/uapi/tcb.h",
    "include/uapi/termios.h",
    "include/uapi/time.h",
    "include/uapi/timeutil.h",
    "include/uapi/uio.h",
    "src/usr/libc/alloca.h",
    "src/usr/libc/assert.h",
    "src/usr/libc/ctype.h",
    "src/usr/libc/getopt.h",
    "src/usr/libc/grp.h",
    "src/usr/libc/inttypes.h",
    "src/usr/libc/limits.h",
    "src/usr/libc/math.h",
    "src/usr/libc/pthread.h",
    "src/usr/libc/pwd.h",
    "src/usr/libc/pty.h",
    "src/usr/libc/sched.h",
    "src/usr/libc/setjmp.h",
    "src/usr/libc/signal.h",
    "src/usr/libc/stdio.h",
    "src/usr/libc/stdlib.h",
    "src/usr/libc/string.h",
    "src/usr/libc/sys/select.h",
    "src/usr/libc/termios.h",
    "src/usr/libc/time.h",
    "src/usr/libc/unistd.h",
)

TOOL_LAUNCHER = """#!/usr/bin/env python3
import os
import sys

tool = os.environ.get({environment!r}, {tool!r})
try:
    os.execvp(tool, [tool, *sys.argv[1:]])
except OSError as exc:
    print(f"{{tool}}: {{exc}}", file=sys.stderr)
    raise SystemExit(127)
"""


def write_executable(path: Path, contents: str) -> None:
    path.write_text(contents, encoding="utf-8")
    path.chmod(0o755)


def archive_listing(archive: Path, ar: str) -> list[str]:
    listing = subprocess.run([ar, "t", str(archive)], check=False, capture_output=True, text=True)
    if listing.returncode != 0:
        raise RuntimeError(f"cannot inspect archive {archive}: {listing.stderr.strip()}")
    return [name for name in listing.stdout.splitlines() if name]


def thin_members(archive: Path, ar: str) -> list[Path]:
    """Resolve llvm-ar's cwd-relative display names to the original objects."""
    members: list[Path] = []
    for name in archive_listing(archive, ar):
        displayed = Path(name)
        candidates = [displayed] if displayed.is_absolute() else [Path.cwd() / displayed, archive.parent / displayed]
        member = next((candidate.resolve() for candidate in candidates if candidate.is_file()), None)
        if member is None:
            raise RuntimeError(f"thin archive member not found: {name} (from {archive})")
        members.append(member)
    return members


def validate_crt0(data: bytes, archive: Path) -> None:
    if len(data) < 20 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise RuntimeError(f"crt0 archive member is not a little-endian ELF64 object: {archive}")
    if struct.unpack_from("<H", data, 16)[0] != 1 or struct.unpack_from("<H", data, 18)[0] != 62:
        raise RuntimeError(f"crt0 archive member is not an x86-64 relocatable object: {archive}")


def extract_crt0(archive: Path, ar: str, destination: Path) -> None:
    if archive.read_bytes()[:8] == b"!<thin>\n":
        members = thin_members(archive, ar)
        if len(members) != 1:
            raise RuntimeError(f"crt0 archive must contain exactly one object, found {len(members)}: {archive}")
        data = members[0].read_bytes()
    else:
        members = archive_listing(archive, ar)
        if len(members) != 1:
            raise RuntimeError(f"crt0 archive must contain exactly one object, found {len(members)}: {archive}")
        with tempfile.TemporaryDirectory(prefix="unios-crt0-") as temporary:
            extracted = subprocess.run([ar, "x", str(archive)], cwd=temporary, check=False, capture_output=True, text=True)
            if extracted.returncode != 0:
                raise RuntimeError(f"cannot extract crt0 archive {archive}: {extracted.stderr.strip()}")
            objects = list(Path(temporary).iterdir())
            if len(objects) != 1 or not objects[0].is_file():
                raise RuntimeError(f"crt0 archive extraction did not produce one object: {archive}")
            data = objects[0].read_bytes()
    validate_crt0(data, archive)
    destination.write_bytes(data)


def materialize_archive(archive: Path, ar: str, destination: Path) -> None:
    if archive.read_bytes()[:8] == b"!<arch>\n":
        shutil.copyfile(archive, destination)
        return
    if archive.read_bytes()[:8] != b"!<thin>\n":
        raise RuntimeError(f"not an LLVM static archive: {archive}")
    members = thin_members(archive, ar)
    if not members:
        raise RuntimeError(f"cannot export an empty libc archive: {archive}")
    result = subprocess.run(
        [ar, "rcsD", str(destination), *(str(member) for member in members)],
        check=False,
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        raise RuntimeError(f"cannot materialize static archive {archive}: {result.stderr.strip()}")


def meson_path(path: Path) -> str:
    return str(path).replace("\\", "\\\\").replace("'", "\\'")


def stage(args: argparse.Namespace) -> None:
    source_root = Path(args.source_root).resolve()
    output = Path(args.output).resolve()
    if output == source_root or output in source_root.parents or output == Path(output.anchor):
        raise RuntimeError(f"refusing unsafe sysroot output directory: {output}")
    if not source_root.is_dir():
        raise RuntimeError(f"source root not found: {source_root}")

    shutil.rmtree(output, ignore_errors=True)
    include_output = output / "include"
    lib_output = output / "lib"
    bin_output = output / "bin"
    include_output.mkdir(parents=True)
    lib_output.mkdir()
    bin_output.mkdir()

    for relative in PUBLIC_HEADERS:
        source = source_root / relative
        if not source.is_file():
            raise RuntimeError(f"allowlisted public header not found: {source}")
        if relative.startswith("src/usr/libc/"):
            destination = include_output / Path(relative).relative_to("src/usr/libc")
        else:
            destination = output / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)

    materialize_archive(Path(args.libc).resolve(), args.ar, lib_output / "libc.a")
    extract_crt0(Path(args.crt0).resolve(), args.ar, lib_output / "crt0.o")
    shutil.copyfile(source_root / "src/usr/user.ld", lib_output / "user.ld")
    # libm and libpthread satisfy conventional static link flags. Their
    # implementations are already in libc.a; these are not extra APIs.
    (lib_output / "libm.a").write_bytes(b"!<arch>\n")
    (lib_output / "libpthread.a").write_bytes(b"!<arch>\n")

    compiler = (source_root / "tools/unios_cc.py").read_text(encoding="utf-8")
    for name in ("x86_64-unios-cc", "x86_64-unios-gcc"):
        write_executable(bin_output / name, compiler)
    tools = {
        "ar": ("llvm-ar", "UNIOS_AR"),
        "ranlib": ("llvm-ranlib", "UNIOS_RANLIB"),
        "strip": ("llvm-strip", "UNIOS_STRIP"),
        "readelf": ("llvm-readelf", "UNIOS_READELF"),
        "nm": ("llvm-nm", "UNIOS_NM"),
        "objcopy": ("llvm-objcopy", "UNIOS_OBJCOPY"),
    }
    for suffix, (tool, environment) in tools.items():
        write_executable(
            bin_output / f"x86_64-unios-{suffix}",
            TOOL_LAUNCHER.format(environment=environment, tool=tool),
        )

    replacements = {
        "@UNIOS_SYSROOT@": meson_path(output),
        "@UNIOS_CC@": meson_path(bin_output / "x86_64-unios-cc"),
        "@UNIOS_AR@": meson_path(bin_output / "x86_64-unios-ar"),
        "@UNIOS_RANLIB@": meson_path(bin_output / "x86_64-unios-ranlib"),
        "@UNIOS_STRIP@": meson_path(bin_output / "x86_64-unios-strip"),
    }
    meson_source = (source_root / "toolchains/unios.ini.in").read_text(encoding="utf-8")
    for placeholder, value in replacements.items():
        meson_source = meson_source.replace(placeholder, value)
    meson_output = output / "share/meson"
    meson_output.mkdir(parents=True)
    (meson_output / "unios.ini").write_text(meson_source, encoding="utf-8")

    cmake_output = output / "share/cmake"
    cmake_output.mkdir(parents=True)
    shutil.copyfile(source_root / "toolchains/unios.cmake", cmake_output / "unios.cmake")
    site_output = output / "share/autoconf"
    site_output.mkdir(parents=True)
    shutil.copyfile(source_root / "toolchains/unios.site", site_output / "unios.site")

    stamp = Path(args.stamp).resolve()
    stamp.parent.mkdir(parents=True, exist_ok=True)
    stamp.write_text(f"{output}\n", encoding="utf-8")


def main() -> int:
    if sys.argv[1:] == ["--list-headers"]:
        print("\n".join(PUBLIC_HEADERS))
        return 0
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-root", required=True)
    parser.add_argument("--output", required=True, help="Derived sysroot directory; replaced on each run.")
    parser.add_argument("--stamp", required=True)
    parser.add_argument("--crt0", required=True, help="Meson crt0 static archive containing exactly one object.")
    parser.add_argument("--libc", required=True, help="Built static libc archive.")
    parser.add_argument("--ar", default="llvm-ar", help="LLVM archiver used to extract the real crt0 object.")
    args = parser.parse_args()
    try:
        stage(args)
    except (OSError, RuntimeError) as exc:
        print(f"stage_sysroot: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
