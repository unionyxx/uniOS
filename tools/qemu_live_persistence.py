#!/usr/bin/env python3
from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


EXPECTED_PAYLOAD = b"uniOS live persistence v1\n"
PERSIST_PATHS = ("::/live-persist.txt", "::/data/Users/root/live-persist.txt")


def run_checked(command: list[str]) -> None:
    result = subprocess.run(command)
    if result.returncode != 0:
        raise RuntimeError(f"command failed with status {result.returncode}: {' '.join(command)}")


def run_boot(qemu_smoke: Path, timeout: str, marker: str, command: list[str]) -> None:
    run_checked([
        sys.executable,
        str(qemu_smoke),
        "--timeout", timeout,
        "--success", marker,
        "--fail", "live persistence: FAIL",
        "--fail", "ktest failure:",
        "--fail", "ktest suite failed",
        "--fail", "=FAIL",
        "--fail", "UNHANDLED EXCEPTION",
        "--fail", "KERNEL PANIC",
        "--",
        *command,
    ])


def copy_from_volume(volume: str, source: str, destination: Path) -> None:
    run_checked(["mcopy", "-i", volume, source, str(destination)])


def assert_missing(volume: str, source: str) -> None:
    result = subprocess.run(["mdir", "-i", volume, source], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode == 0:
        raise RuntimeError(f"host still sees {source} after the second boot removed it")


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify FAT32 live-root persistence across two real QEMU boots.")
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--work-image", required=True, type=Path)
    parser.add_argument("--qemu-smoke", required=True, type=Path)
    parser.add_argument("--etc-passwd", required=True, type=Path)
    parser.add_argument("--reject-trailing-marker", action="store_true")
    parser.add_argument("--partition-offset", type=int, default=2048 * 512)
    parser.add_argument("--timeout", default="120")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.command and args.command[0] == "--":
        args.command = args.command[1:]
    if not args.command:
        parser.error("missing QEMU command")
    if args.partition_offset < 0 or args.partition_offset % 512 != 0:
        parser.error("--partition-offset must be a nonnegative multiple of 512")
    for tool in ("mcopy", "mdir"):
        if shutil.which(tool) is None:
            parser.error(f"{tool} is required for independent host-side FAT verification")

    source = args.image.resolve()
    work = args.work_image.resolve()
    if source == work:
        parser.error("--work-image must differ from --image")
    work.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, work)
    command = [part.replace("{image}", str(work)) for part in args.command]
    volume = f"{work}@@{args.partition_offset}"
    expected_passwd = args.etc_passwd.read_bytes()
    temporary_parent = Path("/tmp/opencode")

    with tempfile.TemporaryDirectory(
        prefix="unios-live-", dir=str(temporary_parent) if temporary_parent.is_dir() else None
    ) as temporary:
        temporary_path = Path(temporary)
        if args.reject_trailing_marker:
            marker = temporary_path / "LIVE.ROOT"
            try:
                copy_from_volume(volume, "::/LIVE.ROOT", marker)
                marker.write_bytes(marker.read_bytes() + b"trailing data\n")
                run_checked(["mcopy", "-o", "-i", volume, str(marker), "::/LIVE.ROOT"])
                run_checked([
                    sys.executable,
                    str(args.qemu_smoke.resolve()),
                    "--timeout", args.timeout,
                    "--success", "ktest suite passed",
                    "--success", "first desktop frame submitted",
                    "--fail", "live FAT32 root mounted from",
                    "--fail", "UNHANDLED EXCEPTION",
                    "--fail", "KERNEL PANIC",
                    "--",
                    *command,
                ])
            except (OSError, RuntimeError) as error:
                print(f"qemu-live-invalid-marker: {error}", file=sys.stderr)
                return 1
            print("qemu-live-invalid-marker: PASS (trailing marker data rejected, UNIFS fallback booted)")
            return 0
        try:
            run_boot(args.qemu_smoke.resolve(), args.timeout, "live persistence: CREATED", command)
            for index, remote in enumerate(PERSIST_PATHS):
                copied = temporary_path / f"created-{index}"
                copy_from_volume(volume, remote, copied)
                if copied.read_bytes() != EXPECTED_PAYLOAD:
                    raise RuntimeError(f"host read a different payload from {remote}")
            passwd = temporary_path / "passwd-first"
            copy_from_volume(volume, "::/etc/passwd", passwd)
            if passwd.read_bytes() != expected_passwd:
                raise RuntimeError("/etc/passwd changed during the first live boot")

            run_boot(args.qemu_smoke.resolve(), args.timeout, "live persistence: VERIFIED", command)
            for remote in PERSIST_PATHS:
                assert_missing(volume, remote)
            passwd = temporary_path / "passwd-second"
            copy_from_volume(volume, "::/etc/passwd", passwd)
            if passwd.read_bytes() != expected_passwd:
                raise RuntimeError("/etc/passwd changed during the second live boot")
        except (OSError, RuntimeError) as error:
            print(f"qemu-live-persistence: {error}", file=sys.stderr)
            return 1

    print("qemu-live-persistence: PASS (two boots, root and alias files, host readback and removal checks)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
