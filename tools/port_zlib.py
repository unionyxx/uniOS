#!/usr/bin/env python3
"""Build upstream zlib for uniOS without executing target programs."""

from __future__ import annotations

import argparse
import gzip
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


def run(command: list[str | Path], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    printable = [str(part) for part in command]
    print("+ " + " ".join(printable), flush=True)
    result = subprocess.run(printable, cwd=cwd, env=env, check=False)
    if result.returncode != 0:
        raise PortError(f"command failed ({result.returncode}): {' '.join(printable)}")


def capture(command: list[str | Path]) -> str:
    result = subprocess.run([str(part) for part in command], text=True, capture_output=True, check=False)
    if result.returncode != 0:
        raise PortError(f"inspection command failed: {' '.join(str(part) for part in command)}\n{result.stderr}")
    return result.stdout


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
        print(f"zlib-port: using verified cached archive {archive}")
        return archive

    archive.parent.mkdir(parents=True, exist_ok=True)
    temporary = archive.with_suffix(archive.suffix + ".tmp")
    temporary.unlink(missing_ok=True)
    print(f"zlib-port: fetching {recipe['url']}")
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
    print(f"zlib-port: verified SHA-256 {actual}")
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
    source = destination / f"zlib-{version}"
    if not (source / "configure").is_file() or not (source / "test/example.c").is_file():
        raise PortError(f"archive did not produce the expected upstream tree: {source}")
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


def match_archive_members(members: list[str], sources: list[str]) -> list[str]:
    expected = [Path(source).with_suffix(".o").name for source in sources]
    if sorted(members) == sorted(expected):
        return members
    remaining = list(members)
    matched = []
    for source in sources:
        suffix = "_" + Path(source).name + ".o"
        candidates = [member for member in remaining if Path(member).name.endswith(suffix)]
        if len(candidates) != 1:
            raise PortError(f"unexpected libz.a members: {members}; cannot identify the object for {source}")
        matched.append(candidates[0])
        remaining.remove(candidates[0])
    if remaining:
        raise PortError(f"unexpected extra libz.a members: {remaining}")
    return matched


def verify_archive(sysroot: Path, archive: Path, sources: list[str], *, require_regular: bool = False) -> None:
    magic = archive.read_bytes()[:8]
    if magic not in (b"!<arch>\n", b"!<thin>\n") or (require_regular and magic != b"!<arch>\n"):
        raise PortError(f"not a suitable static archive: {archive}")
    ar = sysroot / "bin/x86_64-unios-ar"
    match_archive_members(capture([ar, "t", archive]).splitlines(), sources)
    nm = sysroot / "bin/x86_64-unios-nm"
    symbols = capture([nm, "--defined-only", archive])
    for symbol in ("adler32", "compress", "crc32", "deflate", "gzopen", "inflate", "uncompress"):
        if not re.search(rf"\b[RT] {re.escape(symbol)}$", symbols, re.MULTILINE):
            raise PortError(f"libz.a does not define {symbol}")


def verify_products(sysroot: Path, build: Path, sources: list[str], *, require_regular: bool = False) -> None:
    verify_archive(sysroot, build / "libz.a", sources, require_regular=require_regular)
    verify_executable(sysroot, build / "example")
    verify_executable(sysroot, build / "minigzip")


def build_configure(recipe: dict, source: Path, sysroot: Path, work: Path) -> Path:
    build = work / "configure-build"
    shutil.rmtree(build, ignore_errors=True)
    build.mkdir(parents=True)
    env = clean_environment(sysroot)
    env.update(
        {
            "CHOST": "x86_64-unios",
            "CC": str(sysroot / "bin/x86_64-unios-cc"),
            "AR": str(sysroot / "bin/x86_64-unios-ar"),
            "RANLIB": str(sysroot / "bin/x86_64-unios-ranlib"),
            "NM": str(sysroot / "bin/x86_64-unios-nm"),
            "CFLAGS": "-O2 -ffunction-sections -fdata-sections",
        }
    )
    run([os.environ.get("UNIOS_SH", "sh"), source / "configure", "--static", "--prefix=/usr"], cwd=build, env=env)

    log = (build / "configure.log").read_text(encoding="utf-8")
    required = [
        f"Building static library libz.a version {recipe['version']}",
        "Checking for size_t... Yes.",
        "Checking for strerror... Yes.",
        "Checking for unistd.h... Yes.",
        "Checking for stdarg.h... Yes.",
        "Checking for vsnprintf() in stdio.h... Yes.",
        "Checking for return value of vsnprintf()... Yes.",
    ]
    missing = [marker for marker in required if marker not in log]
    if missing:
        raise PortError("configure did not prove the required cross-only feature path: " + "; ".join(missing))
    # zlib's handwritten configure executes a probe only after size_t fails.
    # Requiring size_t above proves that this target execution branch was not taken.
    if "Checking for a pointer-size integer type" in log:
        raise PortError("configure unexpectedly entered its target-execution size_t fallback")

    makefile = (build / "Makefile").read_text(encoding="utf-8")
    if not re.search(r"^SHAREDLIB=$", makefile, re.MULTILINE) or not re.search(
        r"^SHAREDLIBV=$", makefile, re.MULTILINE
    ):
        raise PortError("configure did not disable every shared-library target")
    run([os.environ.get("UNIOS_MAKE", "make"), f"-j{min(os.cpu_count() or 1, 8)}", "static"], cwd=build, env=env)
    if list(build.glob("libz.so*")):
        raise PortError("shared zlib artifacts were produced despite --static")
    verify_products(sysroot, build, recipe["sources"], require_regular=True)
    print("zlib-port: handwritten configure backend PASS (static libz.a, example, minigzip; no target execution)")
    return build


def meson_quote(value: str | Path) -> str:
    return "'" + str(value).replace("\\", "\\\\").replace("'", "\\'") + "'"


def build_meson(recipe: dict, source: Path, sysroot: Path, work: Path) -> Path:
    meson = shutil.which(os.environ.get("UNIOS_MESON", "meson"))
    if meson is None:
        raise PortError("Meson backend requested but meson is not installed")

    project = work / "meson-project"
    build = work / "meson-build"
    shutil.rmtree(project, ignore_errors=True)
    shutil.rmtree(build, ignore_errors=True)
    project.mkdir(parents=True)

    zconf = (source / "zconf.h.in").read_text(encoding="utf-8")
    for header in ("HAVE_UNISTD_H", "HAVE_STDARG_H"):
        original = f"#ifdef {header}    /* may be set to #if 1 by ./configure */"
        replacement = f"#if 1    /* uniOS sysroot provides {header} */"
        if zconf.count(original) != 1:
            raise PortError(f"cannot configure upstream zconf.h.in marker for {header}")
        zconf = zconf.replace(original, replacement)
    (project / "zconf.h").write_text(zconf, encoding="utf-8")

    c_args = [
        "-O2",
        "-ffunction-sections",
        "-fdata-sections",
        "-D_LARGEFILE64_SOURCE=1",
        "-DHAVE_HIDDEN",
        "-I" + str(project),
        "-I" + str(source),
    ]
    lines = [
        "project('unios-zlib', 'c', version : {0}, default_options : ['c_std=c11', 'default_library=static'])".format(
            meson_quote(recipe["version"])
        ),
        "port_c_args = [" + ", ".join(meson_quote(arg) for arg in c_args) + "]",
        "zlib = static_library('z', [",
    ]
    lines += ["  " + meson_quote(source / name) + "," for name in recipe["sources"]]
    lines += [
        "], c_args : port_c_args)",
        "executable('example', " + meson_quote(source / "test/example.c") + ", link_with : zlib, c_args : port_c_args)",
        "executable('minigzip', " + meson_quote(source / "test/minigzip.c") + ", link_with : zlib, c_args : port_c_args)",
        "",
    ]
    (project / "meson.build").write_text("\n".join(lines), encoding="utf-8")

    env = clean_environment(sysroot)
    run(
        [
            meson,
            "setup",
            build,
            project,
            "--cross-file",
            sysroot / "share/meson/unios.ini",
            "--buildtype",
            "release",
        ],
        env=env,
    )
    run([meson, "compile", "-C", build], env=env)
    verify_products(sysroot, build, recipe["sources"])
    print("zlib-port: Meson backend PASS (independent static libz.a, example, minigzip; no target execution)")
    return build


def write_fixture(recipe: dict, compressed: Path, expected: Path) -> None:
    size = int(recipe["fixture_size"])
    if size < 4096 or size > 16384:
        raise PortError("fixture_size must keep the guest capture bounded (4096..16384)")
    payload = bytes((index * 37 + index // 251) & 0xFF for index in range(size))
    compressed.parent.mkdir(parents=True, exist_ok=True)
    expected.parent.mkdir(parents=True, exist_ok=True)
    expected.write_bytes(payload)
    with compressed.open("wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", compresslevel=9, fileobj=raw, mtime=0) as stream:
            stream.write(payload)
    with gzip.open(compressed, "rb") as stream:
        if stream.read() != payload:
            raise PortError("host-generated gzip fixture did not reproduce its payload")


def copy_output(source: Path, destination: Path) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)


def export_archive(sysroot: Path, source: Path, destination: Path, work: Path, sources: list[str]) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    if source.read_bytes()[:8] == b"!<arch>\n":
        shutil.copyfile(source, destination)
        return

    # Meson may choose a thin archive. Export its members into a standalone
    # regular archive so the result never depends on build-directory objects.
    extracted = work / "archive-export"
    shutil.rmtree(extracted, ignore_errors=True)
    extracted.mkdir(parents=True)
    ar = sysroot / "bin/x86_64-unios-ar"
    members = capture([ar, "t", source]).splitlines()
    expected = [Path(name).with_suffix(".o").name for name in sources]
    matched = match_archive_members(members, sources)
    for member, name in zip(matched, expected, strict=True):
        shutil.copyfile(member, extracted / name)
    destination.unlink(missing_ok=True)
    run([ar, "rc", destination.resolve(), *expected], cwd=extracted)
    run([sysroot / "bin/x86_64-unios-ranlib", destination.resolve()])
    shutil.rmtree(extracted)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--recipe", type=Path, required=True)
    parser.add_argument("--sysroot", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--backend", choices=("configure", "meson", "both"), default="both")
    parser.add_argument("--example", type=Path, required=True)
    parser.add_argument("--minigzip", type=Path, required=True)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--fixture", type=Path, required=True)
    parser.add_argument("--fixture-expected", type=Path, required=True)
    parser.add_argument("--license", type=Path, required=True)
    args = parser.parse_args()

    try:
        recipe = json.loads(args.recipe.read_text(encoding="utf-8"))
        if recipe["name"] != "zlib" or recipe["version"] != "1.3.1":
            raise PortError("this driver is pinned to upstream zlib 1.3.1")
        sysroot = args.sysroot.resolve()
        work = args.work_dir.resolve()
        archive = fetch_archive(recipe, work)
        source = extract_archive(archive, work, recipe["version"])

        configure_build = None
        meson_build = None
        if args.backend in ("configure", "both"):
            configure_build = build_configure(recipe, source, sysroot, work)
        if args.backend in ("meson", "both"):
            meson_build = build_meson(recipe, source, sysroot, work)
        selected = configure_build if configure_build is not None else meson_build
        assert selected is not None

        copy_output(selected / "example", args.example)
        copy_output(selected / "minigzip", args.minigzip)
        export_archive(sysroot, selected / "libz.a", args.library, work, recipe["sources"])
        copy_output(source / "LICENSE", args.license)
        verify_executable(sysroot, args.example)
        verify_executable(sysroot, args.minigzip)
        verify_archive(sysroot, args.library, recipe["sources"], require_regular=True)
        write_fixture(recipe, args.fixture, args.fixture_expected)
        print(f"zlib-port: {recipe['name']} {recipe['version']} ready; upstream SHA-256 {recipe['sha256']}")
    except (KeyError, OSError, PortError, subprocess.SubprocessError, tarfile.TarError) as exc:
        print(f"zlib-port: FAIL: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
