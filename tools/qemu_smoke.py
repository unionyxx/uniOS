#!/usr/bin/env python3
from __future__ import annotations

import argparse
import subprocess
import sys
import threading
import time


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run QEMU until expected serial smoke-test markers appear.")
    parser.add_argument("--timeout", type=float, default=30.0, help="Maximum runtime in seconds.")
    parser.add_argument("--hold", type=float, default=0.0, help="Seconds to keep QEMU running after success markers.")
    parser.add_argument("--expect-exit", type=int, help="Require QEMU to exit naturally with this status after the markers.")
    parser.add_argument("--repeat", type=int, default=1, help="Number of complete QEMU runs.")
    parser.add_argument("--success", action="append", default=[], help="Required output substring.")
    parser.add_argument("--fail", action="append", default=[], help="Fail immediately if this substring appears.")
    parser.add_argument("command", nargs=argparse.REMAINDER, help="QEMU command after --.")
    args = parser.parse_args()
    if args.command and args.command[0] == "--":
        args.command = args.command[1:]
    if not args.command:
        parser.error("missing QEMU command")
    return args


def terminate_process(proc: subprocess.Popen) -> None:
    if proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=3.0)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=3.0)


def run_once(args: argparse.Namespace, iteration: int) -> int:
    output = bytearray()
    lock = threading.Lock()

    proc = subprocess.Popen(
        args.command,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )

    def reader() -> None:
        assert proc.stdout is not None
        while True:
            chunk = proc.stdout.readline()
            if not chunk:
                break
            with lock:
                output.extend(chunk)
            # Pass bytes through untouched: line-by-line decoding can split
            # multi-byte UTF-8 sequences and garble kernel log output.
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()

    thread = threading.Thread(target=reader, daemon=True)
    thread.start()

    deadline = time.monotonic() + args.timeout
    success_seen = False
    failure_seen = None

    try:
        while time.monotonic() < deadline:
            with lock:
                text = output.decode("utf-8", errors="replace")

            failure_seen = next((pattern for pattern in args.fail if pattern in text), None)
            if failure_seen:
                break

            if all(pattern in text for pattern in args.success) and not success_seen:
                success_seen = True
                if args.hold > 0:
                    hold_deadline = time.monotonic() + args.hold
                    while time.monotonic() < hold_deadline and proc.poll() is None:
                        with lock:
                            hold_text = output.decode("utf-8", errors="replace")
                        failure_seen = next((pattern for pattern in args.fail if pattern in hold_text), None)
                        if failure_seen:
                            break
                        time.sleep(0.1)
                if args.expect_exit is None:
                    break

            if proc.poll() is not None:
                break

            time.sleep(0.1)
    except KeyboardInterrupt:
        print(f"\nqemu-smoke[{iteration}]: interrupted", file=sys.stderr)

    exit_before_cleanup = proc.poll()
    terminate_process(proc)
    thread.join(timeout=2.0)

    with lock:
        text = output.decode("utf-8", errors="replace")

    failure_seen = failure_seen or next((pattern for pattern in args.fail if pattern in text), None)
    if failure_seen:
        print(f"\nqemu-smoke[{iteration}]: failed after seeing marker: {failure_seen}", file=sys.stderr)
        return 1

    missing = [pattern for pattern in args.success if pattern not in text]
    if missing:
        detail = (
            f"QEMU exited early with status {exit_before_cleanup}"
            if exit_before_cleanup is not None
            else "timed out waiting for markers"
        )
        print(f"\nqemu-smoke[{iteration}]: missing success marker(s): {', '.join(missing)} ({detail})",
              file=sys.stderr)
        return 1

    if args.expect_exit is not None:
        if exit_before_cleanup is None:
            print(f"\nqemu-smoke[{iteration}]: guest did not exit naturally before the timeout", file=sys.stderr)
            return 1
        if exit_before_cleanup != args.expect_exit:
            print(
                f"\nqemu-smoke[{iteration}]: guest exited with status {exit_before_cleanup}, "
                f"expected {args.expect_exit}",
                file=sys.stderr,
            )
            return 1

    print(f"\nqemu-smoke[{iteration}]: success markers observed")
    return 0


def main() -> int:
    args = parse_args()
    if args.repeat < 1:
        print("qemu-smoke: --repeat must be at least 1", file=sys.stderr)
        return 2
    for iteration in range(1, args.repeat + 1):
        result = run_once(args, iteration)
        if result != 0:
            return result
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130)
