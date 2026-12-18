#!/usr/bin/env python3
"""Cross-build pinned HTTP-only curl without running target code."""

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


NAME = "curl"
VERSION = "8.24.0"
ARCHIVE = "curl-8.24.0.tar.xz"
URL = "https://curl.se/download/curl-8.24.0.tar.xz"
SHA256 = "fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174"
# Keep the generic freestanding host distinct from the native build machine.
# The staged compiler wrapper selects the actual uniOS target and sysroot.
HOST = "x86_64-unknown-none"
CFLAGS = "-O2 -ffunction-sections -fdata-sections"
# CURL_SIZEOF(size_t) includes only <sys/types.h>, and curl's public multi.h
# uses fd_set on unknown systems without including <sys/select.h>. Supply those
# real type definitions to every compile instead of caching probe answers.
CPPFLAGS = "-include stddef.h -include sys/select.h"
LDFLAGS = "-static -Wl,--fatal-warnings -Wl,--gc-sections"

CONFIGURE_OPTIONS = (
    "--disable-dependency-tracking",
    "--disable-shared",
    "--enable-static",
    "--disable-fast-install",
    "--without-pic",
    "--disable-ares",
    "--disable-rt",
    "--disable-libgcc",
    "--without-backtrace",
    "--disable-httpsrr",
    "--disable-ech",
    "--disable-ssls-export",
    "--disable-proxy-http3",
    "--enable-http",
    "--disable-ftp",
    "--disable-file",
    "--disable-ipfs",
    "--disable-ldap",
    "--disable-ldaps",
    "--disable-rtsp",
    "--disable-proxy",
    "--disable-dict",
    "--disable-telnet",
    "--disable-tftp",
    "--disable-pop3",
    "--disable-imap",
    "--disable-smtp",
    "--disable-gopher",
    "--disable-mqtt",
    "--disable-manual",
    "--disable-docs",
    "--disable-libcurl-option",
    "--disable-unity",
    "--disable-ipv6",
    "--disable-ca-native",
    "--disable-ca-search",
    "--disable-ca-search-safe",
    "--disable-openssl-auto-load-config",
    "--disable-threaded-resolver",
    "--disable-sspi",
    "--disable-kerberos-auth",
    "--disable-negotiate-auth",
    "--disable-aws",
    "--disable-httpsig",
    "--disable-unix-sockets",
    "--disable-socketpair",
    "--disable-doh",
    "--disable-alt-svc",
    "--disable-hsts",
    "--disable-websockets",
    "--without-ssl",
    "--without-openssl",
    "--without-gnutls",
    "--without-mbedtls",
    "--without-wolfssl",
    "--without-rustls",
    "--without-schannel",
    "--without-amissl",
    "--without-apple-sectrust",
    "--without-default-ssl-backend",
    "--without-ca-bundle",
    "--without-ca-path",
    "--without-ca-embed",
    "--without-ca-fallback",
    "--without-zlib",
    "--without-brotli",
    "--without-zstd",
    "--without-gssapi",
    "--without-libpsl",
    "--without-libgsasl",
    "--without-libssh2",
    "--without-libssh",
    "--without-ldap",
    "--without-winidn",
    "--without-apple-idn",
    "--without-libidn2",
    "--without-nghttp2",
    "--without-ngtcp2",
    "--without-nghttp3",
    "--without-quiche",
    "--without-libuv",
    "--without-zsh-functions-dir",
    "--without-fish-functions-dir",
)

REQUIRED_DISABLED_FEATURES = (
    "CURL_DISABLE_ALTSVC",
    "CURL_DISABLE_AWS",
    "CURL_DISABLE_DICT",
    "CURL_DISABLE_DOH",
    "CURL_DISABLE_FILE",
    "CURL_DISABLE_FTP",
    "CURL_DISABLE_GOPHER",
    "CURL_DISABLE_HSTS",
    "CURL_DISABLE_HTTPSIG",
    "CURL_DISABLE_IMAP",
    "CURL_DISABLE_IPFS",
    "CURL_DISABLE_KERBEROS_AUTH",
    "CURL_DISABLE_LDAP",
    "CURL_DISABLE_LDAPS",
    "CURL_DISABLE_LIBCURL_OPTION",
    "CURL_DISABLE_MQTT",
    "CURL_DISABLE_NEGOTIATE_AUTH",
    "CURL_DISABLE_POP3",
    "CURL_DISABLE_PROXY",
    "CURL_DISABLE_RTSP",
    "CURL_DISABLE_SMTP",
    "CURL_DISABLE_SOCKETPAIR",
    "CURL_DISABLE_TELNET",
    "CURL_DISABLE_TFTP",
    "CURL_DISABLE_WEBSOCKETS",
)

REJECTED_FEATURES = (
    "CURL_CA_BUNDLE",
    "CURL_CA_FALLBACK",
    "CURL_CA_NATIVE",
    "CURL_CA_PATH",
    "CURL_CA_SEARCH_SAFE",
    "CURL_DEFAULT_SSL_BACKEND",
    "CURL_DISABLE_HTTP",
    "CURL_HAVE_ZLIB",
    "CURL_WITH_MULTI_SSL",
    "HAVE_BROTLI",
    "HAVE_GSSAPI",
    "HAVE_GSSAPPLE",
    "HAVE_GSSGNU",
    "HAVE_LIBBROTLIDEC",
    "HAVE_LIBIDN2",
    "HAVE_LIBPSL_H",
    "HAVE_LIBSSH",
    "HAVE_LIBSSH2",
    "HAVE_LIBSSL",
    "HAVE_LIBZSTD",
    "HAVE_NGHTTP2_NGHTTP2_H",
    "HAVE_NGHTTP3_NGHTTP3_H",
    "HAVE_NGTCP2_NGTCP2_H",
    "HAVE_OPENSSL_CRYPTO_H",
    "HAVE_OPENSSL_SSL_H",
    "HAVE_ZSTD",
    "USE_AMISSL",
    "USE_ARES",
    "USE_BACKTRACE",
    "USE_ECH",
    "USE_GNUTLS",
    "USE_GSASL",
    "USE_HTTPSRR",
    "USE_IPV6",
    "USE_LIBPSL",
    "USE_LIBSSH",
    "USE_LIBSSH2",
    "USE_LIBUV",
    "USE_MBEDTLS",
    "USE_NGHTTP2",
    "USE_NGHTTP3",
    "USE_NGTCP2",
    "USE_OPENLDAP",
    "USE_OPENSSL",
    "USE_PROXY_HTTP3",
    "USE_QUICHE",
    "USE_RESOLV_ARES",
    "USE_RESOLV_THREADED",
    "USE_RUSTLS",
    "USE_SCHANNEL",
    "USE_SSLS_EXPORT",
    "USE_UNIX_SOCKETS",
    "USE_WINDOWS_SSPI",
    "USE_WOLFSSL",
)

PREREQUISITE_PROBES = {
    "getaddrinfo/freeaddrinfo": r"""
#include <netdb.h>
int main(int argc, char **argv)
{
  struct addrinfo *result = 0;
  int error = getaddrinfo(argc > 1 ? argv[1] : "127.0.0.1", "80", 0, &result);
  if(result)
    freeaddrinfo(result);
  return error;
}
""",
    "fcntl O_NONBLOCK": r"""
#include <fcntl.h>
int main(int argc, char **argv)
{
  int flags;
  (void)argv;
  flags = fcntl(argc, F_GETFL);
  return fcntl(argc, F_SETFL, flags | O_NONBLOCK);
}
""",
    "poll": r"""
#include <poll.h>
int main(int argc, char **argv)
{
  struct pollfd item;
  (void)argv;
  item.fd = argc;
  item.events = POLLIN;
  item.revents = 0;
  return poll(&item, 1, 0);
}
""",
    "select": r"""
#include <sys/select.h>
int main(int argc, char **argv)
{
  fd_set readers;
  struct timeval timeout;
  (void)argv;
  FD_ZERO(&readers);
  FD_SET(argc, &readers);
  timeout.tv_sec = 0;
  timeout.tv_usec = 0;
  return select(argc + 1, &readers, 0, 0, &timeout);
}
""",
    "bsearch": r"""
#include <stdlib.h>
static int compare(const void *left, const void *right)
{
  int a = *(const int *)left;
  int b = *(const int *)right;
  return (a > b) - (a < b);
}
int main(int argc, char **argv)
{
  int values[2];
  (void)argv;
  values[0] = 0;
  values[1] = 1;
  return bsearch(&argc, values, 2, sizeof(values[0]), compare) == 0;
}
""",
}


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
        print(f"curl-port: using verified cached archive {archive}")
        return archive

    archive.parent.mkdir(parents=True, exist_ok=True)
    temporary = archive.with_suffix(archive.suffix + ".tmp")
    temporary.unlink(missing_ok=True)
    print(f"curl-port: fetching {recipe['url']}")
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
    print(f"curl-port: verified SHA-256 {actual}")
    return archive


def extract_archive(archive: Path, work: Path, version: str) -> Path:
    destination = work / "upstream"
    shutil.rmtree(destination, ignore_errors=True)
    destination.mkdir(parents=True)
    root = f"curl-{version}"
    with tarfile.open(archive, "r:xz") as tar:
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
        "COPYING",
        "include/curl/curlver.h",
        "lib/curl_config.h.in",
        "lib/http.c",
        "src/tool_main.c",
        "src/Makefile.in",
    )
    if any(not (source / name).is_file() for name in expected):
        raise PortError(f"archive did not produce the expected upstream release tree: {source}")
    version_header = (source / "include/curl/curlver.h").read_text(encoding="utf-8")
    if f'#define LIBCURL_VERSION "{version}"' not in version_header:
        raise PortError("upstream curlver.h does not match the pinned release")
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
        "LD_LIBRARY_PATH",
        "CURL_LIBRARY_PATH",
        "PKG_CONFIG_PATH",
        "PKG_CONFIG_LIBDIR",
        "PKG_CONFIG_SYSROOT_DIR",
        "MAKE",
        "MAKEFLAGS",
        "GNUMAKEFLAGS",
        "MFLAGS",
        "MAKELEVEL",
    ):
        env.pop(name, None)
    # Never accept probe answers supplied by the caller. The site file below
    # contains only reviewed target facts, not POSIX feature shortcuts.
    for name in list(env):
        if name.startswith(("ac_cv_", "am_cv_", "gl_cv_", "gt_cv_", "lt_cv_", "curl_cv_", "xc_cv_")):
            env.pop(name, None)
    env["PATH"] = str(sysroot / "bin") + os.pathsep + env.get("PATH", "")
    env["LC_ALL"] = "C"
    return env


def verify_prerequisites(sysroot: Path, work: Path, env: dict[str, str]) -> None:
    directory = work / "prerequisites"
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir(parents=True)
    compiler = sysroot / "bin/x86_64-unios-cc"
    records = []
    failures = []
    for name, contents in PREREQUISITE_PROBES.items():
        slug = name.replace("/", "-").replace(" ", "-")
        source = directory / f"{slug}.c"
        executable = directory / f"{slug}.elf"
        source.write_text(contents.lstrip(), encoding="utf-8")
        command = [compiler, *CFLAGS.split(), source, *LDFLAGS.split(), "-o", executable]
        print("+ " + printable(command), flush=True)
        result = subprocess.run(arguments(command), env=env, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, check=False)
        records.append("$ " + printable(command) + "\n" + result.stdout)
        if result.returncode != 0:
            failures.append(name)
    log = directory / "compile-link.log"
    log.write_text("\n".join(records), encoding="utf-8")
    if failures:
        raise PortError(
            "sysroot prerequisite compile/link probes failed: " + ", ".join(failures) + f"; see {log}\n"
            + "\n".join(records)
        )
    print("curl-port: real getaddrinfo/freeaddrinfo, fcntl O_NONBLOCK, poll, select, and bsearch probes PASS")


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
    match = re.search(rf"^{re.escape(name)}[ \t]*=[ \t]*(.*)$", makefile, re.MULTILINE)
    if match is None:
        raise PortError(f"generated Makefile has no {name} assignment")
    return match.group(1).strip()


def configure_summary(log: str, name: str) -> str:
    matches = re.findall(rf"^  {re.escape(name)}:\s*(.*?)\s*$", log, re.MULTILINE)
    if len(matches) != 1:
        raise PortError(f"configure summary did not contain exactly one {name} result")
    return matches[0]


def verify_configure(build: Path, output: Path, build_triplet: str) -> None:
    log = output.read_text(encoding="utf-8")
    required = [
        "checking whether we are cross compiling... yes",
        f"checking build system type... {build_triplet}",
        f"checking host system type... {HOST}",
        "checking if fcntl can be linked... yes",
        "checking if fcntl is prototyped... yes",
        "checking if fcntl is compilable... yes",
        "checking if fcntl might be used... yes",
        "checking if fcntl O_NONBLOCK is compilable... yes",
        "checking if fcntl O_NONBLOCK might be used... yes",
        "checking how to set a socket into non-blocking mode... fcntl O_NONBLOCK",
        "checking if freeaddrinfo can be linked... yes",
        "checking if freeaddrinfo is prototyped... yes",
        "checking if freeaddrinfo is compilable... yes",
        "checking if freeaddrinfo might be used... yes",
        "checking if getaddrinfo can be linked... yes",
        "checking if getaddrinfo is prototyped... yes",
        "checking if getaddrinfo is compilable... yes",
        "checking if getaddrinfo might be used... yes",
        "checking for poll... yes",
        "checking size of size_t... 8",
        "checking size of curl_off_t... 8",
    ]
    missing = [marker for marker in required if marker not in log]
    if missing:
        raise PortError("configure did not prove the required cross-only feature path: " + "; ".join(missing))
    if "checking if getaddrinfo seems to work" in log:
        raise PortError("configure attempted its target-execution getaddrinfo probe")
    if "WARNING: unrecognized options:" in log:
        raise PortError("configure did not recognize the complete HTTP-only option boundary")

    if configure_summary(log, "Host setup") != HOST:
        raise PortError("configure summary recorded the wrong host triplet")
    if configure_summary(log, "curl version") != VERSION:
        raise PortError("configure summary recorded the wrong curl version")
    if configure_summary(log, "Protocols") != "http":
        raise PortError("configure did not restrict supported protocols to HTTP")
    if configure_summary(log, "Build libcurl") != "Shared=no, Static=yes":
        raise PortError("configure did not select a static-only libcurl")
    for name in ("SSL", "SSH", "zlib", "brotli", "zstd", "GSS-API", "GSASL", "IPv6", "Unix sockets", "IDN",
                 "LDAP", "LDAPS", "IPFS/IPNS", "RTSP", "PSL", "HTTP2", "HTTP3", "proxy-HTTP3", "ECH",
                 "HTTPS RR", "SSLS-EXPORT"):
        if not configure_summary(log, name).startswith("no"):
            raise PortError(f"configure unexpectedly enabled {name}")
    if not configure_summary(log, "resolver").startswith("blocking"):
        raise PortError("configure did not select the blocking getaddrinfo resolver")
    if not configure_summary(log, "HTTP1").startswith("enabled"):
        raise PortError("configure did not enable the internal HTTP/1 implementation")

    config = (build / "lib/curl_config.h").read_text(encoding="utf-8")
    require_defines(
        config,
        (
            "HAVE_FCNTL",
            "HAVE_FCNTL_H",
            "HAVE_FCNTL_O_NONBLOCK",
            "HAVE_FREEADDRINFO",
            "HAVE_GETADDRINFO",
            "HAVE_NETDB_H",
            "HAVE_POLL",
            "HAVE_POLL_H",
            "HAVE_RECV",
            "HAVE_SEND",
            "HAVE_SOCKET",
            "HAVE_SYS_SELECT_H",
            *REQUIRED_DISABLED_FEATURES,
        ),
    )
    reject_defines(config, REJECTED_FEATURES)
    if not re.search(rf'^#define CURL_OS "{re.escape(HOST)}"$', config, re.MULTILINE):
        raise PortError("configure recorded the wrong CURL_OS host triplet")
    for name in ("SIZEOF_SIZE_T", "SIZEOF_CURL_OFF_T"):
        if not re.search(rf"^#define {name} 8$", config, re.MULTILINE):
            raise PortError(f"configure did not derive the required 64-bit {name} result")

    makefile = (build / "Makefile").read_text(encoding="utf-8")
    if makefile_assignment(makefile, "SUPPORT_PROTOCOLS") != "HTTP":
        raise PortError("generated Makefile does not restrict libcurl to HTTP")
    for name in ("LIBCURL_PC_LIBS_PRIVATE", "LIBCURL_PC_REQUIRES_PRIVATE", "ZLIB_LIBS"):
        if makefile_assignment(makefile, name):
            raise PortError(f"generated Makefile selected an optional host dependency through {name}")


def build_curl(source: Path, sysroot: Path, work: Path) -> Path:
    build = work / "build"
    shutil.rmtree(build, ignore_errors=True)
    build.mkdir(parents=True)
    env = clean_environment(sysroot)
    env.update(
        {
            "CONFIG_SITE": str(sysroot / "share/autoconf/unios.site"),
            "CC": str(sysroot / "bin/x86_64-unios-cc"),
            "AR": str(sysroot / "bin/x86_64-unios-ar"),
            "RANLIB": str(sysroot / "bin/x86_64-unios-ranlib"),
            "NM": str(sysroot / "bin/x86_64-unios-nm"),
            "STRIP": str(sysroot / "bin/x86_64-unios-strip"),
            "PKG_CONFIG": "false",
            "CFLAGS": CFLAGS,
            "CPPFLAGS": CPPFLAGS,
            "LDFLAGS": LDFLAGS,
            "LIBS": "",
        }
    )
    verify_prerequisites(sysroot, work, env)
    build_triplet = capture([os.environ.get("UNIOS_CLANG", "clang"), "-dumpmachine"]).strip()
    if not build_triplet or build_triplet == HOST:
        raise PortError(f"invalid native build triplet: {build_triplet!r}")
    configure_output = build / "configure-output.log"
    run_configure(
        [
            os.environ.get("UNIOS_SH", "sh"),
            source / "configure",
            "--cache-file=/dev/null",
            f"--build={build_triplet}",
            f"--host={HOST}",
            *CONFIGURE_OPTIONS,
        ],
        cwd=build,
        env=env,
        log=configure_output,
    )
    verify_configure(build, configure_output, build_triplet)
    run([os.environ.get("UNIOS_MAKE", "make"), f"-j{min(os.cpu_count() or 1, 8)}"], cwd=build, env=env)
    executable = build / "src/curl"
    verify_executable(sysroot, executable)
    if list((build / "lib").glob("**/*.so*")) or list((build / "lib").glob("**/*.dylib")):
        raise PortError("shared libcurl artifacts were produced despite static-only configuration")
    for generated in (
        "Makefile",
        "config.log",
        "config.status",
        "curl-config",
        "libcurl.pc",
        "lib/Makefile",
        "lib/curl_config.h",
        "lib/stamp-h1",
        "src/Makefile",
        "src/tool_ca_embed.c",
    ):
        if (source / generated).exists():
            raise PortError(f"out-of-tree build contaminated the upstream source with {generated}")
    print("curl-port: upstream configure backend PASS (HTTP-only, blocking resolver, static ET_EXEC)")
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
            raise PortError("this driver is pinned to the verified upstream curl 8.24.0 release")
        sysroot = args.sysroot.resolve()
        work = args.work_dir.resolve()
        archive = fetch_archive(recipe, work)
        source = extract_archive(archive, work, recipe["version"])
        executable = build_curl(source, sysroot, work)
        copy_output(executable, args.executable)
        copy_output(source / "COPYING", args.license)
        verify_executable(sysroot, args.executable)
        print(f"curl-port: {recipe['name']} {recipe['version']} ready; upstream SHA-256 {recipe['sha256']}")
    except (KeyError, OSError, PortError, subprocess.SubprocessError, tarfile.TarError) as exc:
        print(f"curl-port: FAIL: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
