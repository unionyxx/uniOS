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
from collections.abc import Callable

PORT = 8931
HELLO_BODY = b"uniOS-smoke-net\n"
HELLO_NAME = "hello.txt"
NTP_PORT = 8123
NTP_UNIX_OFFSET = 2208988800  # seconds between the 1900 and 1970 epochs

CURL_GET_BODY = b"uniOS-curl-get\n"
CURL_EXPECTED_HOST = f"10.0.2.2:{PORT}"
CURL_USER_AGENT = "uniOS-curl-smoke/1.0"
CURL_CHUNKED_PIECES = (b"uniOS-", b"curl-", b"chunked\n")
CURL_CHUNKED_BODY = b"".join(CURL_CHUNKED_PIECES)
CURL_FINAL_BODY = b"uniOS-curl-final\n"
CURL_ECHO_BODY = b"uniOS-curl-echo-request\n"
CURL_ECHO_HEADER = "X-UniOS-Smoke"
CURL_ECHO_VALUE = "curl-echo"
CURL_LARGE_BODY = bytes(range(256)) * 257  # 65,792 bytes: 64 KiB plus one 256-byte pattern.
CURL_NOT_FOUND_BODY = b"uniOS-curl-not-found\n"
CURL_BAD_REQUEST_BODY = b"uniOS-curl-bad-request\n"
CURL_METHOD_NOT_ALLOWED_BODY = b"uniOS-curl-method-not-allowed\n"
CURL_ECHO_MAX_REQUEST = 4096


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


class SmokeHTTPServer(http.server.ThreadingHTTPServer):
    def __init__(
        self, server_address: tuple[str, int], handler: Callable[..., http.server.BaseHTTPRequestHandler]
    ) -> None:
        super().__init__(server_address, handler)
        self.curl_get_requests: list[tuple[str | None, str | None]] = []
        self.curl_records_lock = threading.Lock()


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    # parse_request() consults this before do_GET/do_POST when deciding whether
    # an HTTP/1.1 connection can be reused.
    protocol_version = "HTTP/1.1"

    def log_message(self, format: str, *args: object) -> None:  # noqa: A002
        pass

    def _respond(
        self,
        status: int,
        body: bytes,
        *,
        content_type: str = "text/plain",
        headers: dict[str, str] | None = None,
        close: bool = False,
    ) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        if headers:
            for name, value in headers.items():
                self.send_header(name, value)
        if close:
            self.send_header("Connection", "close")
            self.close_connection = True
        self.end_headers()
        self.wfile.write(body)

    def _curl_get(self) -> None:
        host_values = self.headers.get_all("Host", [])
        agent_values = self.headers.get_all("User-Agent", [])
        host = host_values[0] if len(host_values) == 1 else None
        agent = agent_values[0] if len(agent_values) == 1 else None
        if isinstance(self.server, SmokeHTTPServer):
            with self.server.curl_records_lock:
                self.server.curl_get_requests.append((host, agent))
        if host != CURL_EXPECTED_HOST or agent != CURL_USER_AGENT:
            self._respond(400, CURL_BAD_REQUEST_BODY)
            return
        self._respond(200, CURL_GET_BODY)

    def _curl_chunked(self) -> None:
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        for piece in CURL_CHUNKED_PIECES:
            self.wfile.write(f"{len(piece):X}\r\n".encode("ascii"))
            self.wfile.write(piece)
            self.wfile.write(b"\r\n")
            self.wfile.flush()
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()

    def _curl_echo(self) -> None:
        lengths = self.headers.get_all("Content-Length", [])
        if len(lengths) != 1 or self.headers.get("Transfer-Encoding") is not None:
            self._respond(400, CURL_BAD_REQUEST_BODY, close=True)
            return
        try:
            length = int(lengths[0], 10)
        except ValueError:
            self._respond(400, CURL_BAD_REQUEST_BODY, close=True)
            return
        if length < 0 or length > CURL_ECHO_MAX_REQUEST:
            self._respond(400, CURL_BAD_REQUEST_BODY, close=True)
            return

        body = self.rfile.read(length)
        header_values = self.headers.get_all(CURL_ECHO_HEADER, [])
        valid = (
            len(body) == length
            and self.command == "POST"
            and body == CURL_ECHO_BODY
            and header_values == [CURL_ECHO_VALUE]
        )
        if not valid:
            self._respond(400, CURL_BAD_REQUEST_BODY, close=len(body) != length)
            return
        self._respond(200, body, content_type="application/octet-stream")

    def do_GET(self) -> None:
        # Keep the kernel's original /hello.txt exchange at HTTP/1.0. Curl
        # routes use HTTP/1.1 so chunked framing and persistent connections
        # follow the same rules as they do outside the smoke harness.
        is_curl = self.path.startswith("/curl/")
        self.protocol_version = "HTTP/1.1" if is_curl else "HTTP/1.0"
        if not is_curl:
            self.close_connection = True
        if self.path == "/curl/get":
            self._curl_get()
        elif self.path == "/curl/chunked":
            self._curl_chunked()
        elif self.path == "/curl/redirect":
            self._respond(302, b"", headers={"Location": "/curl/final"})
        elif self.path == "/curl/final":
            self._respond(200, CURL_FINAL_BODY)
        elif self.path == "/curl/echo":
            self._respond(405, CURL_METHOD_NOT_ALLOWED_BODY, headers={"Allow": "POST"})
        elif self.path == "/curl/large":
            self._respond(200, CURL_LARGE_BODY, content_type="application/octet-stream")
        elif self.path == "/curl/notfound":
            self._respond(404, CURL_NOT_FOUND_BODY)
        else:
            super().do_GET()

    def do_POST(self) -> None:
        is_curl = self.path.startswith("/curl/")
        self.protocol_version = "HTTP/1.1" if is_curl else "HTTP/1.0"
        if not is_curl:
            self.close_connection = True
        if self.path == "/curl/echo":
            self._curl_echo()
        else:
            self.send_error(501, "Unsupported method (%r)", self.command)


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
            server = SmokeHTTPServer(("127.0.0.1", PORT), handler)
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
