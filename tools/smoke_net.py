#!/usr/bin/env python3
"""smoke-net: qemu_smoke wrapper with host-side HTTP and NTP servers.

Boots the uniOS image with slirp user networking and asserts the kernel net
self-test summary markers (arp/ping/http/ntp PASS). The HTTP leg fetches
hello.txt from the guest's 10.0.2.2 (slirp maps it to host loopback), so a
real python http.server must be listening on 127.0.0.1:8931 before QEMU
starts. The NTP leg sends an SNTP request to 10.0.2.2:8123, answered by a
small UDP responder below with the host's real UTC (an unprivileged port so
CI needs no root). Every QEMU invocation gets fresh servers; teardown always
runs.
"""

from __future__ import annotations

import http.server
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

PORT = 8931
HELLO_BODY = b"uniOS-smoke-net\n"
HELLO_NAME = "hello.txt"
NTP_PORT = 8123
NTP_UNIX_OFFSET = 2208988800  # seconds between the 1900 and 1970 epochs


def split_args(argv: list[str]) -> tuple[str | None, list[str]]:
    """Extract --qemu-smoke PATH; pass every other argument through verbatim."""
    qemu_smoke: str | None = None
    rest: list[str] = []
    i = 0
    while i < len(argv):
        if argv[i] == "--qemu-smoke" and i + 1 < len(argv):
            qemu_smoke = argv[i + 1]
            i += 2
            continue
        rest.append(argv[i])
        i += 1
    return qemu_smoke, rest


def wait_for_server(port: int, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return
        except OSError:
            time.sleep(0.1)
    raise RuntimeError(f"http server on 127.0.0.1:{port} did not come up")


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, format: str, *args: object) -> None:  # noqa: A002
        pass


class NtpResponder(threading.Thread):
    """Minimal SNTP server: stratum-2 server-mode replies carrying host UTC.

    Echoes the client's transmit timestamp in originate so the guest can
    reject stale packets, and stamps receive/transmit with the host clock.
    """

    def __init__(self) -> None:
        super().__init__(daemon=True)
        self.stop_event = threading.Event()
        self.ready = threading.Event()

    def run(self) -> None:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.bind(("127.0.0.1", NTP_PORT))
        except OSError as e:
            print(f"smoke-net: cannot bind NTP 127.0.0.1:{NTP_PORT} ({e})", file=sys.stderr)
            return
        sock.settimeout(0.5)
        self.ready.set()
        while not self.stop_event.is_set():
            try:
                data, addr = sock.recvfrom(1500)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) < 48:
                continue
            now = time.time()
            sec = int(now) + NTP_UNIX_OFFSET
            frac = int((now % 1.0) * (1 << 32)) & 0xFFFFFFFF
            stamp = struct.pack(">II", sec, frac)
            resp = bytearray(48)
            resp[0] = 0x24  # LI=0, VN=4, Mode=4 (server)
            resp[1] = 2  # stratum 2 (secondary reference)
            resp[2] = 4  # poll interval
            resp[3] = 0xEC  # precision ~2^-20 s
            resp[12:16] = b"LOCL"  # reference identifier
            resp[16:24] = stamp  # reference timestamp
            resp[24:32] = data[40:48]  # originate = client transmit
            resp[32:40] = stamp  # receive timestamp
            resp[40:48] = stamp  # transmit timestamp
            try:
                sock.sendto(resp, addr)
            except OSError:
                break
        sock.close()


def main() -> int:
    qemu_smoke, rest = split_args(sys.argv[1:])
    if not qemu_smoke:
        print("smoke-net: --qemu-smoke <path> is required", file=sys.stderr)
        return 2

    served = tempfile.mkdtemp(prefix="unios-smoke-net-")
    orig_cwd = os.getcwd()
    try:
        with open(os.path.join(served, HELLO_NAME), "wb") as f:
            f.write(HELLO_BODY)

        # Serve from the tempdir without chdir-ing into it: a Windows host
        # cannot clean up a directory that is the process CWD.
        handler = lambda *req, **kw: QuietHandler(*req, directory=served, **kw)  # noqa: E731
        try:
            server = http.server.ThreadingHTTPServer(("127.0.0.1", PORT), handler)
        except OSError as e:
            print(f"smoke-net: cannot bind 127.0.0.1:{PORT} ({e})", file=sys.stderr)
            return 2
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        ntp = NtpResponder()
        ntp.start()
        try:
            wait_for_server(PORT)
            if not ntp.ready.wait(timeout=5.0):
                print(f"smoke-net: NTP responder on 127.0.0.1:{NTP_PORT} did not come up", file=sys.stderr)
                return 2
            cmd = [sys.executable, qemu_smoke] + rest
            return subprocess.run(cmd).returncode
        finally:
            ntp.stop_event.set()
            ntp.join(timeout=2.0)
            server.shutdown()
            server.server_close()
    finally:
        os.chdir(orig_cwd)
        shutil.rmtree(served, ignore_errors=True)

    return 2


if __name__ == "__main__":
    sys.exit(main())
