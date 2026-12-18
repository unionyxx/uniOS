#!/usr/bin/env python3
from __future__ import annotations

import filecmp
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from dataclasses import dataclass
from pathlib import Path

from build_efi_image import (
    BYTES_PER_SECTOR,
    DEFAULT_HEADROOM,
    FAT32_RESERVED_SECTORS,
    FAT32_ROOT_CLUSTER,
    FAT_COUNT,
    LIVE_ROOT_HEADROOM,
    LIVE_ROOT_MARKER_CONTENT,
    Fat32Builder,
    allocated_payload_size,
    choose_fat32_layout,
    create_fat_image,
    lfn_checksum,
    make_lfn_dir_entries,
    make_vfat_dir_entries,
    read_rootfs,
    required_fat32_image_size,
    required_image_size,
    short_name_for,
)


def decode_lfn_entries(raw: bytes) -> tuple[str, bytes]:
    chunks: list[tuple[int, bytes]] = []
    offset = 0
    while offset + 32 <= len(raw):
        entry = raw[offset:offset + 32]
        offset += 32
        if entry[11] != 0x0F:
            short_name = entry[:11]
            chunks.sort(key=lambda item: item[0])
            encoded = b"".join(chunk for _, chunk in chunks)
            decoded = encoded.decode("utf-16-le").split("\x00", 1)[0]
            return decoded.rstrip("\uffff"), short_name
        payload = entry[1:11] + entry[14:26] + entry[28:32]
        chunks.append((entry[0] & 0x1F, payload))
    raise AssertionError("missing short directory entry")


def fat32_chain(image: bytes, first_cluster: int) -> list[int]:
    sectors_per_fat = struct.unpack_from("<I", image, 36)[0]
    fat_offset = FAT32_RESERVED_SECTORS * BYTES_PER_SECTOR
    chain = []
    cluster = first_cluster
    while cluster < 0x0FFFFFF8:
        if cluster in chain:
            raise AssertionError("FAT chain contains a cycle")
        chain.append(cluster)
        cluster = struct.unpack_from("<I", image, fat_offset + cluster * 4)[0] & 0x0FFFFFFF
    return chain


@dataclass
class ParsedEntry:
    name: str
    short_name: bytes
    attr: int
    cluster: int
    size: int


class Fat32Reader:
    def __init__(self, image: bytes):
        self.image = image
        self.bytes_per_sector = struct.unpack_from("<H", image, 11)[0]
        self.sectors_per_cluster = image[13]
        self.reserved_sectors = struct.unpack_from("<H", image, 14)[0]
        self.fat_count = image[16]
        self.sectors_per_fat = struct.unpack_from("<I", image, 36)[0]
        self.root_cluster = struct.unpack_from("<I", image, 44)[0]
        self.total_sectors = struct.unpack_from("<I", image, 32)[0]
        self.first_data_sector = self.reserved_sectors + self.fat_count * self.sectors_per_fat
        self.cluster_count = (self.total_sectors - self.first_data_sector) // self.sectors_per_cluster
        self.cluster_size = self.bytes_per_sector * self.sectors_per_cluster
        self.label = image[71:82].decode("ascii").rstrip(" ")

    def chain(self, first_cluster: int) -> list[int]:
        if first_cluster == 0:
            return []
        chain = []
        cluster = first_cluster
        while cluster < 0x0FFFFFF8:
            if cluster < 2 or cluster >= self.cluster_count + 2:
                raise AssertionError(f"invalid cluster number: {cluster:#x}")
            if cluster in chain:
                raise AssertionError("FAT chain contains a cycle")
            chain.append(cluster)
            entry_offset = self.reserved_sectors * self.bytes_per_sector + cluster * 4
            cluster = struct.unpack_from("<I", self.image, entry_offset)[0] & 0x0FFFFFFF
            if 0x0FFFFFF0 <= cluster <= 0x0FFFFFF7:
                raise AssertionError(f"reserved or bad cluster in chain: {cluster:#x}")
        return chain

    def chain_data(self, first_cluster: int, size: int | None = None) -> bytes:
        chunks = []
        for cluster in self.chain(first_cluster):
            sector = self.first_data_sector + (cluster - 2) * self.sectors_per_cluster
            offset = sector * self.bytes_per_sector
            chunks.append(self.image[offset:offset + self.cluster_size])
        data = b"".join(chunks)
        return data if size is None else data[:size]

    def entries(self, cluster: int) -> list[ParsedEntry]:
        entries = []
        lfn_chunks: list[tuple[int, bytes, int]] = []
        raw = self.chain_data(cluster)
        for offset in range(0, len(raw), 32):
            entry = raw[offset:offset + 32]
            if entry[0] == 0:
                break
            if entry[0] == 0xE5:
                lfn_chunks = []
                continue
            if entry[11] == 0x0F:
                if entry[0] & 0x40:
                    lfn_chunks = []
                payload = entry[1:11] + entry[14:26] + entry[28:32]
                lfn_chunks.append((entry[0] & 0x1F, payload, entry[13]))
                continue

            short_name = entry[:11]
            stem = short_name[:8].decode("ascii").rstrip(" ")
            extension = short_name[8:].decode("ascii").rstrip(" ")
            name = stem + (f".{extension}" if extension else "")
            if lfn_chunks:
                lfn_chunks.sort(key=lambda item: item[0])
                if [sequence for sequence, _, _ in lfn_chunks] != list(range(1, len(lfn_chunks) + 1)):
                    raise AssertionError("invalid LFN sequence")
                if any(checksum != lfn_checksum(short_name) for _, _, checksum in lfn_chunks):
                    raise AssertionError("invalid LFN checksum")
                encoded = b"".join(chunk for _, chunk, _ in lfn_chunks)
                name = encoded.decode("utf-16-le").split("\x00", 1)[0]
                lfn_chunks = []
            first_cluster = (struct.unpack_from("<H", entry, 20)[0] << 16) | struct.unpack_from("<H", entry, 26)[0]
            entries.append(ParsedEntry(name, short_name, entry[11], first_cluster,
                                       struct.unpack_from("<I", entry, 28)[0]))
        return entries

    def entry(self, path: str) -> ParsedEntry:
        components = [component for component in path.split("/") if component]
        cluster = self.root_cluster
        found = None
        for component in components:
            found = next((entry for entry in self.entries(cluster)
                          if entry.name not in (".", "..") and entry.name.casefold() == component.casefold()), None)
            if found is None:
                raise KeyError(path)
            cluster = found.cluster
        if found is None:
            raise KeyError(path)
        return found

    def read_file(self, path: str) -> bytes:
        entry = self.entry(path)
        if entry.attr & 0x10:
            raise IsADirectoryError(path)
        return self.chain_data(entry.cluster, entry.size)


class FatTreeAssertions:
    def assert_valid_tree(self, reader: Fat32Reader) -> None:
        used_clusters: set[int] = set()

        def check_chain(entry: ParsedEntry) -> list[int]:
            chain = reader.chain(entry.cluster)
            self.assertTrue(used_clusters.isdisjoint(chain),
                            f"cross-linked cluster chain at {entry.name!r}")
            used_clusters.update(chain)
            return chain

        def visit(path: tuple[str, ...], cluster: int, parent_cluster: int) -> None:
            entries = reader.entries(cluster)
            aliases = [entry.short_name for entry in entries
                       if entry.name not in (".", "..") and entry.attr != 0x08]
            self.assertEqual(len(aliases), len(set(aliases)), f"duplicate short aliases in {'/'.join(path)}")
            if not path:
                self.assertEqual(cluster, FAT32_ROOT_CLUSTER)
                self.assertFalse(any(entry.name in (".", "..") for entry in entries))
                labels = [entry for entry in entries if entry.attr == 0x08]
                self.assertEqual(len(labels), 1)
                self.assertEqual(labels[0].name, reader.label)
                self.assertEqual(labels[0].cluster, 0)
            else:
                dot = next(entry for entry in entries if entry.name == ".")
                dotdot = next(entry for entry in entries if entry.name == "..")
                self.assertEqual(dot.cluster, cluster)
                expected_parent = 0 if parent_cluster == FAT32_ROOT_CLUSTER else parent_cluster
                self.assertEqual(dotdot.cluster, expected_parent)

            for entry in entries:
                if entry.name in (".", "..") or entry.attr == 0x08:
                    continue
                child_path = path + (entry.name,)
                if entry.attr == 0x10:
                    self.assertEqual(entry.size, 0)
                    self.assertNotEqual(entry.cluster, 0)
                    check_chain(entry)
                    visit(child_path, entry.cluster, cluster)
                else:
                    self.assertEqual(entry.attr, 0x20, f"nonstandard file attributes on {child_path}")
                    chain = check_chain(entry)
                    if entry.size:
                        self.assertNotEqual(entry.cluster, 0)
                        self.assertEqual(len(chain), (entry.size + reader.cluster_size - 1) // reader.cluster_size)
                    else:
                        self.assertEqual(entry.cluster, 0)
                        self.assertEqual(chain, [])

        root_entry = ParsedEntry("", b"", 0x10, reader.root_cluster, 0)
        check_chain(root_entry)
        visit((), reader.root_cluster, 0)

        allocated = set()
        fat_offset = reader.reserved_sectors * reader.bytes_per_sector
        for cluster in range(2, reader.cluster_count + 2):
            value = struct.unpack_from("<I", reader.image, fat_offset + cluster * 4)[0] & 0x0FFFFFFF
            if value:
                allocated.add(cluster)
        self.assertEqual(allocated, used_clusters, "lost or unaccounted FAT chains")
        free_clusters = struct.unpack_from("<I", reader.image, reader.bytes_per_sector + 488)[0]
        self.assertEqual(free_clusters, reader.cluster_count - len(used_clusters))


class FatImageTests(FatTreeAssertions, unittest.TestCase):
    def test_short_names_and_checksums(self) -> None:
        self.assertEqual(short_name_for("foo.txt", set()), b"FOO     TXT")
        self.assertEqual(short_name_for("Long File Name.txt", set()), b"LONGFI~1TXT")
        used = {b"FOO     TXT"}
        self.assertEqual(short_name_for("foo.txt", used), b"FOO~1   TXT")
        short_name = b"LONGFI~1TXT"
        checksum = 0
        for value in short_name:
            checksum = (((checksum & 1) << 7) + (checksum >> 1) + value) & 0xFF
        self.assertEqual(lfn_checksum(short_name), checksum)

    def test_lfn_round_trip_and_layout(self) -> None:
        for name in ("foo.txt", "A long file.name.txt", "Zażółć gęślą jaźń 😀.txt", "x" * 255):
            with self.subTest(name=name):
                raw = make_lfn_dir_entries(name, 0x20, 7, 123, set())
                decoded, short_name = decode_lfn_entries(raw)
                self.assertEqual(decoded, name)
                self.assertEqual(len(raw) % 32, 0)
                for offset in range(0, len(raw) - 32, 32):
                    self.assertEqual(raw[offset + 11], 0x0F)
                    self.assertEqual(raw[offset + 13], lfn_checksum(short_name))
                self.assertLessEqual(len(raw) // 32 - 1, 20)

        plain = make_vfat_dir_entries("KERNEL.ELF", 0x20, 3, 4, set())
        self.assertEqual(len(plain), 32)
        self.assertEqual(plain[:11], b"KERNEL  ELF")

    def test_invalid_names(self) -> None:
        for name in ("", ".", "..", "bad/name", "trailing.", "trailing ", "x" * 256, "control\n", "\ud800"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                make_vfat_dir_entries(name, 0x20, 1, 0, set())

    def test_multi_cluster_directories_and_determinism(self) -> None:
        def populate(builder: Fat32Builder, reverse: bool) -> None:
            indices = range(39, -1, -1) if reverse else range(40)
            for index in indices:
                builder.add_file([f"root file with a long name {index:02}.txt"], f"root {index}".encode())
            directories = ["Users", "EFI"]
            if reverse:
                directories.reverse()
            for directory in directories:
                for index in range(12):
                    builder.add_file([directory, "nested directory", f"payload {index:02}.bin"], bytes([index]) * 1700)
            builder.add_file(["KERNEL.ELF"], b"kernel")
            builder.add_file(["empty"], b"")

        first = Fat32Builder(36 * 1024 * 1024, "UNI_TEST")
        second = Fat32Builder(36 * 1024 * 1024, "UNI_TEST")
        populate(first, False)
        populate(second, True)
        first_image = first.finalise(hidden_sectors=0)
        second_image = second.finalise(hidden_sectors=0)
        self.assertEqual(first_image, second_image)
        self.assertGreater(len(fat32_chain(first_image, first.root.cluster)), 1)
        for directory in first.root.children.values():
            nested = directory.children["nested directory"]
            self.assertGreater(len(fat32_chain(first_image, nested.cluster)), 1)
        self.assertEqual(first.root.files["empty"].cluster, 0)

        sectors_per_fat = struct.unpack_from("<I", first_image, 36)[0]
        first_fat = FAT32_RESERVED_SECTORS * BYTES_PER_SECTOR
        second_fat = first_fat + sectors_per_fat * BYTES_PER_SECTOR
        fat_size = sectors_per_fat * BYTES_PER_SECTOR
        self.assertEqual(
            first_image[first_fat:first_fat + fat_size],
            first_image[second_fat:second_fat + fat_size],
        )
        self.assertEqual(FAT_COUNT, 2)
        self.assert_valid_tree(Fat32Reader(first_image))

    def test_literal_short_names_are_reserved_before_lfn_aliases(self) -> None:
        builder = Fat32Builder(36 * 1024 * 1024, "UNI_TEST")
        builder.add_file(["A Long Filename.txt"], b"long")
        builder.add_file(["ALONGF~1.TXT"], b"short")
        image = builder.finalise(hidden_sectors=0)
        reader = Fat32Reader(image)
        self.assertEqual(reader.read_file("A Long Filename.txt"), b"long")
        self.assertEqual(reader.read_file("ALONGF~1.TXT"), b"short")
        self.assertNotEqual(reader.entry("A Long Filename.txt").short_name,
                            reader.entry("ALONGF~1.TXT").short_name)
        self.assert_valid_tree(reader)

    def test_image_size_includes_slack_directories_fats_and_headroom(self) -> None:
        payload = b"x" * 4097
        files = {("many files", f"payload {index:05}.bin"): payload for index in range(20000)}
        directories = {("many files",)}
        old_estimate = required_image_size(list(files.values()))
        image_size = required_fat32_image_size(files, directories)
        self.assertGreater(image_size, old_estimate)

        total_sectors = image_size // BYTES_PER_SECTOR
        sectors_per_cluster, _, cluster_count = choose_fat32_layout(total_sectors)
        cluster_size = sectors_per_cluster * BYTES_PER_SECTOR
        allocated = allocated_payload_size(files, directories, cluster_size)
        available = cluster_count * cluster_size
        self.assertGreaterEqual(available - allocated, DEFAULT_HEADROOM)

        small_files = dict(list(files.items())[:200])
        small_size = required_fat32_image_size(small_files, directories)
        builder = Fat32Builder(small_size, "UNI_TEST")
        for path in sorted(small_files):
            builder.add_file(list(path), small_files[path])
        image = builder.finalise(hidden_sectors=0)
        small_allocated = allocated_payload_size(small_files, directories, builder.cluster_size)
        self.assertEqual((builder.next_free_cluster - 2) * builder.cluster_size, small_allocated)
        self.assert_valid_tree(Fat32Reader(image))

        live_size = required_fat32_image_size(small_files, directories, LIVE_ROOT_HEADROOM)
        live_spc, _, live_clusters = choose_fat32_layout(live_size // BYTES_PER_SECTOR)
        live_allocated = allocated_payload_size(small_files, directories, live_spc * BYTES_PER_SECTOR)
        self.assertGreaterEqual(live_clusters * live_spc * BYTES_PER_SECTOR - live_allocated, LIVE_ROOT_HEADROOM)

    def test_case_folded_collisions_are_rejected(self) -> None:
        builder = Fat32Builder(36 * 1024 * 1024, "UNI_TEST")
        builder.add_file(["Users", "Notes.txt"], b"one")
        with self.assertRaises(ValueError):
            builder.add_file(["Users", "notes.TXT"], b"two")
        self.assertIs(builder.ensure_dir(["users"]), builder.root.children["Users"])

    def test_case_variant_directory_insertion_is_deterministic(self) -> None:
        paths = [(("Users", "one.txt"), b"one"), (("users", "two.txt"), b"two")]
        images = []
        for ordered_paths in (paths, list(reversed(paths))):
            builder = Fat32Builder(36 * 1024 * 1024, "UNI_TEST")
            for path, data in ordered_paths:
                builder.add_file(list(path), data)
            images.append(builder.finalise(hidden_sectors=0))
        self.assertEqual(images[0], images[1])
        reader = Fat32Reader(images[0])
        self.assertEqual(reader.read_file("Users/one.txt"), b"one")
        self.assertEqual(reader.read_file("users/two.txt"), b"two")
        self.assert_valid_tree(reader)


def populate_live_rootfs(root: Path, reverse: bool = False) -> None:
    directories = ["bin", "etc", "usr/share", "var/empty-dir", "many"]
    files = [
        ("bin/hello live.txt", b"hello from the live root\n" * 300),
        ("bin/.hidden", b"hidden payload"),
        ("etc/EMPTY.BIN", b""),
        ("etc/live.conf", b"live=true\n"),
        ("usr/share/Zażółć gęślą jaźń 😀.bin", bytes(range(256)) * 9),
        ("A Long Filename.txt", b"long-name payload"),
        ("ALONGF~1.TXT", b"literal short-name payload"),
    ]
    files.extend((f"many/long payload {index:02}.txt", bytes([index]) * 1700) for index in range(48))
    if reverse:
        directories.reverse()
        files.reverse()
    for directory in directories:
        (root / directory).mkdir(parents=True, exist_ok=True)
    for name, data in files:
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)


class LiveImageTests(FatTreeAssertions, unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.temporary_directory = tempfile.TemporaryDirectory(prefix="unios-live-image-tests-")
        cls.temp = Path(cls.temporary_directory.name)
        cls.bootloader = cls.temp / "BOOTX64.EFI.input"
        cls.kernel = cls.temp / "KERNEL.ELF.input"
        cls.unifs = cls.temp / "UNIFS.IMG.input"
        cls.bootloader.write_bytes(bytes(range(256)) * 33)
        cls.kernel.write_bytes(b"\x7fELF" + bytes(range(251)) * 37)
        cls.unifs.write_bytes(b"unifs" * 3000)
        cls.rootfs = cls.temp / "rootfs"
        cls.rootfs.mkdir()
        populate_live_rootfs(cls.rootfs)
        cls.image = cls.temp / "live-fat.img"
        script = Path(__file__).with_name("build_efi_image.py")
        command = [
            sys.executable,
            str(script),
            "--mode", "fat",
            "--bootloader", str(cls.bootloader),
            "--kernel", str(cls.kernel),
            "--unifs", str(cls.unifs),
            "--rootfs", str(cls.rootfs),
            "--label", "UNI_LIVE",
            str(cls.image),
        ]
        subprocess.run(command, check=True, capture_output=True, text=True)
        cls.reader = Fat32Reader(cls.image.read_bytes())

    @classmethod
    def tearDownClass(cls) -> None:
        cls.temporary_directory.cleanup()

    def test_live_root_and_fallback_payloads(self) -> None:
        self.assertEqual(self.reader.read_file("LIVE.ROOT"), LIVE_ROOT_MARKER_CONTENT)
        self.assertEqual(self.reader.entry("LIVE.ROOT").attr, 0x20)
        self.assertEqual(self.reader.read_file("EFI/BOOT/BOOTX64.EFI"), self.bootloader.read_bytes())
        self.assertEqual(self.reader.read_file("KERNEL.ELF"), self.kernel.read_bytes())
        self.assertEqual(self.reader.read_file("UNIFS.IMG"), self.unifs.read_bytes())
        self.assertEqual(self.reader.read_file("bin/hello live.txt"), b"hello from the live root\n" * 300)
        self.assertEqual(self.reader.read_file("bin/.hidden"), b"hidden payload")
        self.assertEqual(self.reader.read_file("usr/share/Zażółć gęślą jaźń 😀.bin"), bytes(range(256)) * 9)
        self.assertEqual(self.reader.read_file("A Long Filename.txt"), b"long-name payload")
        self.assertEqual(self.reader.read_file("ALONGF~1.TXT"), b"literal short-name payload")
        self.assertEqual(self.reader.read_file("etc/EMPTY.BIN"), b"")
        self.assertEqual(self.reader.entry("etc/EMPTY.BIN").cluster, 0)
        empty_entries = self.reader.entries(self.reader.entry("var/empty-dir").cluster)
        self.assertEqual([entry.name for entry in empty_entries], [".", ".."])
        self.assertGreater(len(self.reader.chain(self.reader.entry("many").cluster)), 1)
        self.assertEqual(self.reader.label, "UNI_LIVE")
        self.assert_valid_tree(self.reader)

    def test_normal_fat_mode_remains_minimal(self) -> None:
        output = self.temp / "normal-fat.img"
        create_fat_image(output, self.bootloader, self.kernel, self.unifs, "UNI_OS")
        reader = Fat32Reader(output.read_bytes())
        self.assertEqual(reader.read_file("EFI/BOOT/BOOTX64.EFI"), self.bootloader.read_bytes())
        self.assertEqual(reader.read_file("KERNEL.ELF"), self.kernel.read_bytes())
        self.assertEqual(reader.read_file("UNIFS.IMG"), self.unifs.read_bytes())
        with self.assertRaises(KeyError):
            reader.entry("LIVE.ROOT")
        with self.assertRaises(KeyError):
            reader.entry("bin")
        self.assert_valid_tree(reader)

    def test_live_image_is_independent_of_rootfs_creation_order(self) -> None:
        second_rootfs = self.temp / "rootfs-reverse"
        second_rootfs.mkdir()
        populate_live_rootfs(second_rootfs, reverse=True)
        output = self.temp / "live-fat-reverse.img"
        create_fat_image(output, self.bootloader, self.kernel, self.unifs, "UNI_LIVE", second_rootfs)
        self.assertTrue(filecmp.cmp(self.image, output, shallow=False))

    def test_rootfs_cannot_replace_required_marker_or_fallbacks(self) -> None:
        for name in ("LIVE.ROOT", "live.root", "KERNEL.ELF", "efi/boot/bootx64.efi"):
            with self.subTest(name=name):
                rootfs = self.temp / f"conflict-{name.replace('/', '-')}"
                path = rootfs / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"conflict")
                with self.assertRaises(ValueError):
                    create_fat_image(self.temp / "conflict.img", self.bootloader, self.kernel, self.unifs,
                                     "UNI_LIVE", rootfs)

    def test_rootfs_rejects_symlinks_and_collects_empty_directories(self) -> None:
        rootfs = self.temp / "collection-rootfs"
        (rootfs / "empty").mkdir(parents=True)
        (rootfs / "file").write_bytes(b"data")
        files, directories = read_rootfs(rootfs)
        self.assertEqual(files, {("file",): b"data"})
        self.assertIn(("empty",), directories)
        (rootfs / "link").symlink_to(rootfs / "file")
        with self.assertRaises(ValueError):
            read_rootfs(rootfs)

    @unittest.skipUnless(shutil.which("fsck.fat"), "fsck.fat is not installed")
    def test_fsck_fat_accepts_live_image(self) -> None:
        result = subprocess.run([shutil.which("fsck.fat"), "-n", str(self.image)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @unittest.skipUnless(shutil.which("mdir") and shutil.which("mcopy"), "mtools is not installed")
    def test_mtools_lists_and_copies_live_files(self) -> None:
        listing = subprocess.run(
            [shutil.which("mdir"), "-i", str(self.image), "::/", "::/bin", "::/var/empty-dir"],
            check=True, capture_output=True, text=True, encoding="utf-8", errors="replace",
        ).stdout
        self.assertIn("LIVE.ROOT", listing)
        self.assertIn("hello live.txt", listing)
        self.assertIn("A Long Filename.txt", listing)
        self.assertIn("empty-dir", listing)

        marker_copy = self.temp / "mtools-LIVE.ROOT"
        payload_copy = self.temp / "mtools-live-payload"
        boot_copy = self.temp / "mtools-BOOTX64.EFI"
        for source, destination in (
            ("::/LIVE.ROOT", marker_copy),
            ("::/bin/hello live.txt", payload_copy),
            ("::/EFI/BOOT/BOOTX64.EFI", boot_copy),
        ):
            result = subprocess.run([shutil.which("mcopy"), "-i", str(self.image), "-o", source, str(destination)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(marker_copy.read_bytes(), LIVE_ROOT_MARKER_CONTENT)
        self.assertEqual(payload_copy.read_bytes(), b"hello from the live root\n" * 300)
        self.assertEqual(boot_copy.read_bytes(), self.bootloader.read_bytes())


if __name__ == "__main__":
    unittest.main()
