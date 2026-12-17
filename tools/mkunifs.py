#!/usr/bin/env python3
"""Pack a directory tree into a UNIFS v1 image consumed by src/fs/unifs/unifs.cpp."""

from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
import tempfile

MAGIC = b"UNIFS v1"
HEADER_FORMAT = "<8sQ"
ENTRY_FORMAT = "<64sQQ"
HEADER_SIZE = struct.calcsize(HEADER_FORMAT)
ENTRY_SIZE = struct.calcsize(ENTRY_FORMAT)
MAX_NAME_BYTES = 63  # 64-byte name field, NUL-terminated
MAX_ENTRIES = 256  # the kernel refuses to mount images with more entries (MAX_FILES * 4)
COPY_BUFFER_SIZE = 1024 * 1024


def collect_entries(source_dir: str) -> list[tuple[str, bool, str | None]]:
    entries: list[tuple[str, bool, str | None]] = []
    for root, dirs, filenames in os.walk(source_dir):
        for dirname in dirs:
            dirpath = os.path.join(root, dirname)
            rel_path = os.path.relpath(dirpath, source_dir).replace(os.sep, "/")
            entries.append((rel_path + "/", True, None))
        for filename in filenames:
            filepath = os.path.join(root, filename)
            rel_path = os.path.relpath(filepath, source_dir).replace(os.sep, "/")
            entries.append((rel_path, False, filepath))
    # Sort so the image layout is identical regardless of platform enumeration order.
    entries.sort(key=lambda item: item[0])
    return entries


def encode_name(name: str) -> bytes:
    name_bytes = name.encode("utf-8")
    if len(name_bytes) > MAX_NAME_BYTES:
        raise SystemExit(f"mkunifs: entry name too long ({len(name_bytes)} > {MAX_NAME_BYTES} bytes): {name}")
    return name_bytes


def create_unifs(source_dir: str, output_file: str) -> None:
    if not os.path.isdir(source_dir):
        raise SystemExit(f"mkunifs: source directory not found: {source_dir}")

    entries = collect_entries(source_dir)
    if not entries:
        raise SystemExit(f"mkunifs: source directory is empty: {source_dir}")
    if len(entries) > MAX_ENTRIES:
        raise SystemExit(f"mkunifs: too many entries ({len(entries)} > {MAX_ENTRIES}); the kernel would refuse to mount")

    names = [encode_name(name) for name, _, _ in entries]
    sizes: list[int] = []
    for name, is_dir, filepath in entries:
        if is_dir:
            sizes.append(0)
            continue
        try:
            sizes.append(os.path.getsize(filepath))
        except OSError as exc:
            raise SystemExit(f"mkunifs: cannot stat {filepath}: {exc}")

    # Identical contents are stored once and every entry with those bytes
    # points at the same data: the core utilities are one program under many
    # command names. Directories and empty files have no data.
    digests: list[bytes | None] = []
    for (_, is_dir, filepath), size in zip(entries, sizes):
        if is_dir or size == 0:
            digests.append(None)
            continue
        digest = hashlib.sha256()
        try:
            with open(filepath, "rb") as src:
                for chunk in iter(lambda: src.read(COPY_BUFFER_SIZE), b""):
                    digest.update(chunk)
        except OSError as exc:
            raise SystemExit(f"mkunifs: failed to read {filepath}: {exc}")
        digests.append(digest.digest())

    data_offset = HEADER_SIZE + len(entries) * ENTRY_SIZE
    offsets: list[int] = []
    stored_at: dict[bytes, int] = {}
    cursor = data_offset
    for digest, size in zip(digests, sizes):
        if digest is None:
            offsets.append(data_offset)
            continue
        if digest not in stored_at:
            stored_at[digest] = cursor
            cursor += size
        offsets.append(stored_at[digest])

    out_dir = os.path.dirname(os.path.abspath(output_file))
    os.makedirs(out_dir, exist_ok=True)
    written_digests: set[bytes] = set()
    with open(output_file, "wb") as out:
        out.write(struct.pack(HEADER_FORMAT, MAGIC, len(entries)))
        for name_bytes, offset, size in zip(names, offsets, sizes):
            out.write(struct.pack(ENTRY_FORMAT, name_bytes, offset, size))

        for (name, is_dir, filepath), size, digest in zip(entries, sizes, digests):
            if is_dir or size == 0 or digest in written_digests:
                continue
            written_digests.add(digest)
            try:
                written = 0
                with open(filepath, "rb") as src:
                    while True:
                        chunk = src.read(COPY_BUFFER_SIZE)
                        if not chunk:
                            break
                        out.write(chunk)
                        written += len(chunk)
            except OSError as exc:
                raise SystemExit(f"mkunifs: failed to read {filepath}: {exc}")
            if written != size:
                raise SystemExit(f"mkunifs: {filepath} changed size while packing ({size} -> {written})")

    total_bytes = cursor
    print(f"Created {output_file} with {len(entries)} files ({len(stored_at)} distinct contents).")


def read_entries(image: str) -> list[tuple[str, int, int]]:
    """The (name, offset, size) entries of a packed image."""
    with open(image, "rb") as packed:
        magic, count = struct.unpack(HEADER_FORMAT, packed.read(HEADER_SIZE))
        if magic != MAGIC:
            raise SystemExit("mkunifs: not a UNIFS v1 image")
        entries = []
        for _ in range(count):
            raw_name, offset, size = struct.unpack(ENTRY_FORMAT, packed.read(ENTRY_SIZE))
            entries.append((raw_name.rstrip(b"\0").decode("utf-8"), offset, size))
        return entries


def self_test() -> int:
    """Identical files share stored data; different files do not."""
    with tempfile.TemporaryDirectory() as work:
        source = os.path.join(work, "tree")
        image = os.path.join(work, "unifs.img")
        os.makedirs(source)
        contents = {"cat": b"same program", "wc": b"same program", "ls": b"same program",
                    "notes.txt": b"something else", "empty": b""}
        for name, data in contents.items():
            with open(os.path.join(source, name), "wb") as out:
                out.write(data)

        create_unifs(source, image)
        entries = dict((name, (offset, size)) for name, offset, size in read_entries(image))
        shared = {entries[name] for name in ("cat", "wc", "ls")}
        if len(shared) != 1 or entries["cat"][1] != len(b"same program"):
            raise SystemExit("mkunifs self-test: identical files were not shared")
        if entries["notes.txt"] == entries["cat"] or entries["notes.txt"][1] != len(b"something else"):
            raise SystemExit("mkunifs self-test: different files share data")
        if entries["empty"][1] != 0:
            raise SystemExit("mkunifs self-test: an empty file has a size")
        # Three names, two distinct contents, one empty file.
        expected = HEADER_SIZE + len(contents) * ENTRY_SIZE + len(b"same program") + len(b"something else")
        if os.path.getsize(image) != expected:
            raise SystemExit(f"mkunifs self-test: image is {os.path.getsize(image)} bytes, expected {expected}")
    print("mkunifs self-test: PASS (identical contents stored once)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack a directory tree into a UNIFS v1 image.")
    parser.add_argument("source_dir", nargs="?", help="Directory whose contents become the image.")
    parser.add_argument("output_file", nargs="?", help="Output unifs.img path.")
    parser.add_argument("--self-test", action="store_true", help="check content sharing and exit.")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.source_dir or not args.output_file:
        parser.error("source_dir and output_file are required")
    create_unifs(args.source_dir, args.output_file)
    return 0


if __name__ == "__main__":
    sys.exit(main())
