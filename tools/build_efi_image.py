#!/usr/bin/env python3
from __future__ import annotations

import argparse
import math
import struct
from dataclasses import dataclass, field
from pathlib import Path


BYTES_PER_SECTOR = 512
RESERVED_SECTORS = 1
FAT_COUNT = 2
ROOT_DIR_ENTRIES = 512
ROOT_DIR_SECTORS = (ROOT_DIR_ENTRIES * 32 + BYTES_PER_SECTOR - 1) // BYTES_PER_SECTOR
MEDIA_DESCRIPTOR = 0xF8
DEFAULT_HEADROOM = 4 * 1024 * 1024
LIVE_ROOT_HEADROOM = 128 * 1024 * 1024
MIN_IMAGE_SIZE = 64 * 1024 * 1024
DEFAULT_DATA_IMAGE_SIZE = 128 * 1024 * 1024
MIN_FAT16_CLUSTERS = 4085
MAX_FAT16_CLUSTERS = 65524
MIN_FAT32_CLUSTERS = 65525
DISK_PARTITION_LBA = 2048
DISK_ALIGNMENT_SECTORS = 2048
MBR_PARTITION_TYPE_FAT32_LBA = 0x0C
FAT32_RESERVED_SECTORS = 32
FAT32_FSINFO_SECTOR = 1
FAT32_BACKUP_BOOT_SECTOR = 6
FAT32_ROOT_CLUSTER = 2
DATA_VOLUME_LABEL = "UNI_DATA"
LIVE_ROOT_MARKER_NAME = "LIVE.ROOT"
LIVE_ROOT_MARKER_CONTENT = b"uniOS live root v1\n"


def _le16(value: int) -> bytes:
    return struct.pack("<H", value)


def _le32(value: int) -> bytes:
    return struct.pack("<I", value)


def align_up(value: int, align: int) -> int:
    return (value + align - 1) // align * align


def fat_name(name: str) -> bytes:
    upper = name.upper()
    parts = upper.split(".")
    if len(parts) > 2:
        raise ValueError(f"unsupported FAT 8.3 name: {name}")
    base = parts[0]
    ext = parts[1] if len(parts) == 2 else ""
    allowed = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$%'-@~`!(){}^#&")
    if not base or len(base) > 8 or len(ext) > 3:
        raise ValueError(f"unsupported FAT 8.3 name: {name}")
    for ch in base + ext:
        if ch not in allowed:
            raise ValueError(f"unsupported FAT 8.3 name character in {name!r}")
    return base.ljust(8).encode("ascii") + ext.ljust(3).encode("ascii")


def required_image_size(files: list[bytes]) -> int:
    total_file_bytes = sum(len(data) for data in files)
    return max(MIN_IMAGE_SIZE, align_up(total_file_bytes + DEFAULT_HEADROOM, 1024 * 1024))


def compute_sectors_per_fat(total_sectors: int, sectors_per_cluster: int) -> tuple[int, int]:
    sectors_per_fat = 1
    while True:
        data_sectors = total_sectors - RESERVED_SECTORS - FAT_COUNT * sectors_per_fat - ROOT_DIR_SECTORS
        cluster_count = data_sectors // sectors_per_cluster
        required = math.ceil(((cluster_count + 2) * 2) / BYTES_PER_SECTOR)
        if required <= sectors_per_fat:
            return sectors_per_fat, cluster_count
        sectors_per_fat = required


def choose_layout(total_sectors: int) -> tuple[int, int, int]:
    for sectors_per_cluster in (1, 2, 4, 8, 16, 32, 64):
        sectors_per_fat, cluster_count = compute_sectors_per_fat(total_sectors, sectors_per_cluster)
        if MIN_FAT16_CLUSTERS <= cluster_count <= MAX_FAT16_CLUSTERS:
            return sectors_per_cluster, sectors_per_fat, cluster_count
    raise ValueError("unable to find a valid FAT16 layout for the requested image size")


def make_boot_sector(total_sectors: int, sectors_per_cluster: int, sectors_per_fat: int, label: str,
                     hidden_sectors: int) -> bytes:
    boot = bytearray(BYTES_PER_SECTOR)
    boot[0:3] = b"\xEB\x3C\x90"
    boot[3:11] = b"uniOSEFI"
    boot[11:13] = _le16(BYTES_PER_SECTOR)
    boot[13] = sectors_per_cluster
    boot[14:16] = _le16(RESERVED_SECTORS)
    boot[16] = FAT_COUNT
    boot[17:19] = _le16(ROOT_DIR_ENTRIES)
    if total_sectors < 0x10000:
        boot[19:21] = _le16(total_sectors)
    else:
        boot[19:21] = _le16(0)
    boot[21] = MEDIA_DESCRIPTOR
    boot[22:24] = _le16(sectors_per_fat)
    boot[24:26] = _le16(63)
    boot[26:28] = _le16(255)
    boot[28:32] = _le32(hidden_sectors)
    if total_sectors >= 0x10000:
        boot[32:36] = _le32(total_sectors)
    boot[36] = 0x80
    boot[38] = 0x29
    boot[39:43] = _le32(0x554E694F)
    boot[43:54] = label.encode("ascii")[:11].ljust(11, b" ")
    boot[54:62] = b"FAT16   "
    boot[510:512] = b"\x55\xAA"
    return bytes(boot)


def set_fat_entry(raw_fat: bytearray, cluster: int, value: int) -> None:
    raw_fat[cluster * 2:(cluster + 1) * 2] = _le16(value & 0xFFFF)


def make_dir_entry(name11: bytes, attr: int, first_cluster: int, size: int) -> bytes:
    entry = bytearray(32)
    entry[0:11] = name11
    entry[11] = attr
    # A fixed, valid FAT epoch keeps image generation deterministic.
    entry[16:18] = _le16(0x0021)  # 1980-01-01: creation and access dates
    entry[18:20] = _le16(0x0021)
    entry[20:22] = _le16((first_cluster >> 16) & 0xFFFF)
    entry[24:26] = _le16(0x0021)  # last-write date
    entry[26:28] = _le16(first_cluster & 0xFFFF)
    entry[28:32] = _le32(size)
    return bytes(entry)


def lfn_checksum(short_name: bytes) -> int:
    checksum = 0
    for value in short_name:
        checksum = ((checksum >> 1) | ((checksum & 1) << 7)) + value
        checksum &= 0xFF
    return checksum


FAT_SHORT_CHARS = frozenset("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$%'-@~`!(){}^#&")
FAT_FORBIDDEN_CHARS = frozenset('"*/:<>?\\|')


def split_long_name(name: str) -> tuple[str, str]:
    try:
        code_units = len(name.encode("utf-16-le")) // 2
    except UnicodeEncodeError as error:
        raise ValueError(f"FAT name is not valid Unicode: {name!r}") from error
    if not name or name in (".", "..") or code_units > 255:
        raise ValueError(f"invalid FAT name length: {name!r}")
    if name[-1] in (" ", ".") or any(ord(ch) < 32 or ch in FAT_FORBIDDEN_CHARS for ch in name):
        raise ValueError(f"invalid FAT name: {name!r}")
    stem, dot, extension = name.rpartition(".")
    if not dot or not stem:
        return name, ""
    return stem, extension


def short_name_for(name: str, used: set[bytes]) -> bytes:
    long_stem, long_extension = split_long_name(name)
    stem = "".join(ch for ch in long_stem.upper() if ch in FAT_SHORT_CHARS)
    extension = "".join(ch for ch in long_extension.upper() if ch in FAT_SHORT_CHARS)[:3]
    if stem and len(stem) <= 8 and len(long_stem) <= 8 and len(long_extension) <= 3:
        candidate = stem.ljust(8).encode("ascii") + extension.ljust(3).encode("ascii")
        if candidate not in used:
            return candidate
    for suffix in range(1, 1000000):
        tail = f"~{suffix}"
        prefix = (stem or "FILE")[: 8 - len(tail)]
        candidate = (prefix + tail).ljust(8).encode("ascii") + extension.ljust(3).encode("ascii")
        if candidate not in used:
            return candidate
    raise ValueError(f"unable to allocate FAT short name for {name!r}")


def lfn_entry_count(name: str) -> int:
    split_long_name(name)
    code_units = len(name.encode("utf-16-le")) // 2
    return (code_units + 12) // 13


def make_lfn_dir_entries(name: str, attr: int, first_cluster: int, size: int, used_short_names: set[bytes]) -> bytes:
    short_name = short_name_for(name, used_short_names)
    used_short_names.add(short_name)
    encoded_name = name.encode("utf-16-le")
    chunks = [encoded_name[index:index + 26] for index in range(0, len(encoded_name), 26)]
    encoded = bytearray()
    for sequence, chunk in reversed(list(enumerate(chunks, start=1))):
        if len(chunk) < 26:
            chunk += b"\x00\x00"
            chunk = chunk.ljust(26, b"\xFF")
        entry = bytearray(32)
        entry[0] = sequence | (0x40 if sequence == len(chunks) else 0)
        entry[1:11] = chunk[:10]
        entry[11] = 0x0F
        entry[12] = 0
        entry[13] = lfn_checksum(short_name)
        entry[14:26] = chunk[10:22]
        entry[26:28] = b"\x00\x00"
        entry[28:32] = chunk[22:26]
        encoded.extend(entry)
    encoded.extend(make_dir_entry(short_name, attr, first_cluster, size))
    return bytes(encoded)


def is_plain_short_name(name: str) -> bool:
    stem, extension = split_long_name(name)
    return (
        name == name.upper()
        and len(stem) <= 8
        and len(extension) <= 3
        and all(ch in FAT_SHORT_CHARS for ch in stem + extension)
    )


def vfat_dir_entry_count(name: str) -> int:
    return 1 if is_plain_short_name(name) else lfn_entry_count(name) + 1


def make_vfat_dir_entries(name: str, attr: int, first_cluster: int, size: int, used_short_names: set[bytes]) -> bytes:
    if is_plain_short_name(name):
        short_name = fat_name(name)
        if short_name in used_short_names:
            raise ValueError(f"duplicate FAT short name: {name!r}")
        used_short_names.add(short_name)
        return make_dir_entry(short_name, attr, first_cluster, size)
    return make_lfn_dir_entries(name, attr, first_cluster, size, used_short_names)


def fat_path_key(path: tuple[str, ...]) -> tuple[str, ...]:
    return tuple(component.casefold() for component in path)


def allocated_payload_size(files: dict[tuple[str, ...], bytes], directories: set[tuple[str, ...]],
                           cluster_size: int) -> int:
    directory_paths = {()}
    for path in directories:
        for length in range(len(path) + 1):
            directory_paths.add(path[:length])
    for path in files:
        if not path:
            raise ValueError("FAT file path is empty")
        for length in range(len(path)):
            directory_paths.add(path[:length])

    entry_counts = {path: 2 if not path else 3 for path in directory_paths}
    for path in directory_paths:
        if path:
            entry_counts[path[:-1]] += vfat_dir_entry_count(path[-1])
    for path in files:
        entry_counts[path[:-1]] += vfat_dir_entry_count(path[-1])

    file_bytes = sum(align_up(len(data), cluster_size) for data in files.values() if data)
    directory_bytes = sum(align_up(count * 32, cluster_size) for count in entry_counts.values())
    return file_bytes + directory_bytes


def required_fat32_image_size(files: dict[tuple[str, ...], bytes], directories: set[tuple[str, ...]],
                              headroom: int = DEFAULT_HEADROOM) -> int:
    # Start with the historical estimate, then account for cluster rounding,
    # directory chains, both FATs, and the requested free-space headroom.
    total_bytes = required_image_size(list(files.values()))
    for _ in range(100):
        total_sectors = total_bytes // BYTES_PER_SECTOR
        sectors_per_cluster, _, cluster_count = choose_fat32_layout(total_sectors)
        cluster_size = sectors_per_cluster * BYTES_PER_SECTOR
        allocated = allocated_payload_size(files, directories, cluster_size)
        available = cluster_count * cluster_size
        required = allocated + headroom
        if available >= required:
            return total_bytes
        total_bytes += max(1024 * 1024, align_up(required - available, 1024 * 1024))
    raise ValueError("unable to size FAT32 image")


@dataclass
class FileNode:
    name: str
    data: bytes
    cluster: int = 0


@dataclass
class DirNode:
    name: str
    parent: "DirNode | None" = None
    children: dict[str, "DirNode"] = field(default_factory=dict)
    files: dict[str, FileNode] = field(default_factory=dict)
    cluster: int = 0


class Fat16Builder:
    def __init__(self, total_bytes: int, label: str):
        total_sectors = total_bytes // BYTES_PER_SECTOR
        self.total_bytes = total_bytes
        self.total_sectors = total_sectors
        self.sectors_per_cluster, self.sectors_per_fat, self.cluster_count = choose_layout(total_sectors)
        self.cluster_size = self.sectors_per_cluster * BYTES_PER_SECTOR
        self.first_root_dir_sector = RESERVED_SECTORS + FAT_COUNT * self.sectors_per_fat
        self.first_data_sector = self.first_root_dir_sector + ROOT_DIR_SECTORS
        self.image = bytearray(total_bytes)
        self.fat = bytearray(self.sectors_per_fat * BYTES_PER_SECTOR)
        self.root = DirNode(name="")
        self.next_free_cluster = 2
        self.label = label

        set_fat_entry(self.fat, 0, 0xFFF8 | MEDIA_DESCRIPTOR)
        set_fat_entry(self.fat, 1, 0xFFFF)

    def root_dir_offset(self) -> int:
        return self.first_root_dir_sector * BYTES_PER_SECTOR

    def cluster_offset(self, cluster: int) -> int:
        sector = self.first_data_sector + (cluster - 2) * self.sectors_per_cluster
        return sector * BYTES_PER_SECTOR

    def allocate_chain(self, size_bytes: int) -> int:
        clusters = max(1, align_up(size_bytes, self.cluster_size) // self.cluster_size)
        first = self.next_free_cluster
        last = first + clusters - 1
        if last >= self.cluster_count + 2:
            raise ValueError("FAT16 image ran out of clusters")
        for cluster in range(first, last):
            set_fat_entry(self.fat, cluster, cluster + 1)
        set_fat_entry(self.fat, last, 0xFFFF)
        self.next_free_cluster = last + 1
        return first

    def write_chain(self, first_cluster: int, data: bytes) -> None:
        cluster = first_cluster
        data_offset = 0
        data_size = len(data)
        while True:
            chunk_end = min(data_offset + self.cluster_size, data_size)
            chunk_size = chunk_end - data_offset
            offset = self.cluster_offset(cluster)
            self.image[offset:offset + chunk_size] = data[data_offset:chunk_end]
            if chunk_size < self.cluster_size:
                self.image[offset + chunk_size:offset + self.cluster_size] = b"\x00" * (self.cluster_size - chunk_size)
            data_offset = chunk_end
            next_value = struct.unpack_from("<H", self.fat, cluster * 2)[0]
            if next_value >= 0xFFF8:
                break
            cluster = next_value

    def ensure_dir(self, path_components: list[str]) -> DirNode:
        node = self.root
        for component in path_components:
            child = node.children.get(component)
            if child is None:
                child = DirNode(name=component, parent=node)
                node.children[component] = child
            node = child
        return node

    def add_file(self, path_components: list[str], data: bytes) -> None:
        directory = self.ensure_dir(path_components[:-1])
        directory.files[path_components[-1]] = FileNode(name=path_components[-1], data=data)

    def allocate_directory_clusters(self, node: DirNode) -> None:
        if node is not self.root:
            node.cluster = self.allocate_chain(self.cluster_size)
        for child in node.children.values():
            self.allocate_directory_clusters(child)

    def populate_file_data(self, node: DirNode) -> None:
        for file_node in node.files.values():
            file_node.cluster = self.allocate_chain(len(file_node.data))
            self.write_chain(file_node.cluster, file_node.data)
        for child in node.children.values():
            self.populate_file_data(child)

    def write_root_directory(self) -> None:
        entries = bytearray()
        for name, child in sorted(self.root.children.items()):
            entries.extend(make_dir_entry(fat_name(name), 0x10, child.cluster, 0))
        for name, file_node in sorted(self.root.files.items()):
            entries.extend(make_dir_entry(fat_name(name), 0x20, file_node.cluster, len(file_node.data)))
        entries.extend(b"\x00" * 32)
        if len(entries) > ROOT_DIR_ENTRIES * 32:
            raise ValueError("root directory exceeds fixed FAT16 root directory size")
        offset = self.root_dir_offset()
        self.image[offset:offset + len(entries)] = entries

    def write_directory(self, node: DirNode) -> None:
        if node is self.root:
            self.write_root_directory()
        else:
            entries = bytearray()
            parent_cluster = node.parent.cluster if node.parent and node.parent is not self.root else 0
            entries.extend(make_dir_entry(b".          ", 0x10, node.cluster, 0))
            entries.extend(make_dir_entry(b"..         ", 0x10, parent_cluster, 0))
            for name, child in sorted(node.children.items()):
                entries.extend(make_dir_entry(fat_name(name), 0x10, child.cluster, 0))
            for name, file_node in sorted(node.files.items()):
                entries.extend(make_dir_entry(fat_name(name), 0x20, file_node.cluster, len(file_node.data)))
            entries.extend(b"\x00" * 32)
            if len(entries) > self.cluster_size:
                raise ValueError(f"directory {node.name or '/'} exceeds one cluster; multi-cluster dirs not implemented")
            self.write_chain(node.cluster, bytes(entries))

        for child in node.children.values():
            self.write_directory(child)

    def finalise(self, hidden_sectors: int) -> bytes:
        self.allocate_directory_clusters(self.root)
        self.populate_file_data(self.root)
        self.write_directory(self.root)

        boot_sector = make_boot_sector(self.total_sectors, self.sectors_per_cluster, self.sectors_per_fat, self.label,
                                       hidden_sectors)
        self.image[0:BYTES_PER_SECTOR] = boot_sector

        first_fat_offset = RESERVED_SECTORS * BYTES_PER_SECTOR
        self.image[first_fat_offset:first_fat_offset + len(self.fat)] = self.fat
        second_fat_offset = first_fat_offset + len(self.fat)
        self.image[second_fat_offset:second_fat_offset + len(self.fat)] = self.fat
        return self.image


def compute_fat32_sectors_per_fat(total_sectors: int, sectors_per_cluster: int) -> tuple[int, int]:
    sectors_per_fat = 1
    while True:
        data_sectors = total_sectors - FAT32_RESERVED_SECTORS - FAT_COUNT * sectors_per_fat
        if data_sectors <= 0:
            raise ValueError("image is too small for FAT32")
        cluster_count = data_sectors // sectors_per_cluster
        required = math.ceil(((cluster_count + 2) * 4) / BYTES_PER_SECTOR)
        if required <= sectors_per_fat:
            return sectors_per_fat, cluster_count
        sectors_per_fat = required


def choose_fat32_layout(total_sectors: int) -> tuple[int, int, int]:
    # Prefer efficient 4 KiB clusters, falling back only when the FAT32
    # cluster-count floor requires smaller allocations on small volumes.
    for sectors_per_cluster in (8, 4, 2, 1):
        sectors_per_fat, cluster_count = compute_fat32_sectors_per_fat(total_sectors, sectors_per_cluster)
        if cluster_count >= MIN_FAT32_CLUSTERS:
            return sectors_per_cluster, sectors_per_fat, cluster_count
    raise ValueError("unable to find a valid FAT32 layout for the requested image size")


def make_fat32_boot_sector(total_sectors: int, sectors_per_cluster: int, sectors_per_fat: int, label: str,
                           hidden_sectors: int) -> bytes:
    boot = bytearray(BYTES_PER_SECTOR)
    boot[0:3] = b"\xEB\x58\x90"
    boot[3:11] = b"uniOSEFI"
    boot[11:13] = _le16(BYTES_PER_SECTOR)
    boot[13] = sectors_per_cluster
    boot[14:16] = _le16(FAT32_RESERVED_SECTORS)
    boot[16] = FAT_COUNT
    boot[17:19] = _le16(0)
    boot[19:21] = _le16(0)
    boot[21] = MEDIA_DESCRIPTOR
    boot[22:24] = _le16(0)
    boot[24:26] = _le16(63)
    boot[26:28] = _le16(255)
    boot[28:32] = _le32(hidden_sectors)
    boot[32:36] = _le32(total_sectors)
    boot[36:40] = _le32(sectors_per_fat)
    boot[40:42] = _le16(0)
    boot[42:44] = _le16(0)
    boot[44:48] = _le32(FAT32_ROOT_CLUSTER)
    boot[48:50] = _le16(FAT32_FSINFO_SECTOR)
    boot[50:52] = _le16(FAT32_BACKUP_BOOT_SECTOR)
    boot[64] = 0x80
    boot[66] = 0x29
    boot[67:71] = _le32(0x554E694F)
    boot[71:82] = label.encode("ascii")[:11].ljust(11, b" ")
    boot[82:90] = b"FAT32   "
    boot[510:512] = b"\x55\xAA"
    return bytes(boot)


def make_fat32_fsinfo(next_free_cluster: int, free_clusters: int) -> bytes:
    fsinfo = bytearray(BYTES_PER_SECTOR)
    fsinfo[0:4] = _le32(0x41615252)
    fsinfo[484:488] = _le32(0x61417272)
    fsinfo[488:492] = _le32(free_clusters)
    fsinfo[492:496] = _le32(next_free_cluster)
    fsinfo[508:512] = _le32(0xAA550000)
    return bytes(fsinfo)


def set_fat32_entry(raw_fat: bytearray, cluster: int, value: int) -> None:
    raw_fat[cluster * 4:(cluster + 1) * 4] = _le32(value & 0x0FFFFFFF)


class Fat32Builder:
    def __init__(self, total_bytes: int, label: str):
        total_sectors = total_bytes // BYTES_PER_SECTOR
        self.total_bytes = total_bytes
        self.total_sectors = total_sectors
        self.sectors_per_cluster, self.sectors_per_fat, self.cluster_count = choose_fat32_layout(total_sectors)
        self.cluster_size = self.sectors_per_cluster * BYTES_PER_SECTOR
        self.first_data_sector = FAT32_RESERVED_SECTORS + FAT_COUNT * self.sectors_per_fat
        self.image = bytearray(total_bytes)
        self.fat = bytearray(self.sectors_per_fat * BYTES_PER_SECTOR)
        self.root = DirNode(name="")
        self.next_free_cluster = FAT32_ROOT_CLUSTER
        self.label = label

        set_fat32_entry(self.fat, 0, 0x0FFFFFF8)
        set_fat32_entry(self.fat, 1, 0x0FFFFFFF)

    def cluster_offset(self, cluster: int) -> int:
        sector = self.first_data_sector + (cluster - 2) * self.sectors_per_cluster
        return sector * BYTES_PER_SECTOR

    def allocate_chain(self, size_bytes: int) -> int:
        clusters = max(1, align_up(size_bytes, self.cluster_size) // self.cluster_size)
        first = self.next_free_cluster
        last = first + clusters - 1
        if last >= self.cluster_count + 2:
            raise ValueError("FAT32 image ran out of clusters")
        for cluster in range(first, last):
            set_fat32_entry(self.fat, cluster, cluster + 1)
        set_fat32_entry(self.fat, last, 0x0FFFFFFF)
        self.next_free_cluster = last + 1
        return first

    def write_chain(self, first_cluster: int, data: bytes) -> None:
        cluster = first_cluster
        data_offset = 0
        data_size = len(data)
        while True:
            chunk_end = min(data_offset + self.cluster_size, data_size)
            chunk_size = chunk_end - data_offset
            offset = self.cluster_offset(cluster)
            self.image[offset:offset + chunk_size] = data[data_offset:chunk_end]
            if chunk_size < self.cluster_size:
                self.image[offset + chunk_size:offset + self.cluster_size] = b"\x00" * (self.cluster_size - chunk_size)
            data_offset = chunk_end
            next_value = struct.unpack_from("<I", self.fat, cluster * 4)[0] & 0x0FFFFFFF
            if next_value >= 0x0FFFFFF8:
                break
            cluster = next_value

    def ensure_dir(self, path_components: list[str]) -> DirNode:
        node = self.root
        for component in path_components:
            split_long_name(component)
            folded = component.casefold()
            if any(name.casefold() == folded for name in node.files):
                raise ValueError(f"FAT directory/file name collision: {component!r}")
            existing_name = next((name for name in node.children if name.casefold() == folded), None)
            if existing_name is None:
                child = DirNode(name=component, parent=node)
                node.children[component] = child
            else:
                child = node.children[existing_name]
                if component < existing_name:
                    del node.children[existing_name]
                    child.name = component
                    node.children[component] = child
            node = child
        return node

    def add_file(self, path_components: list[str], data: bytes) -> None:
        if not path_components:
            raise ValueError("FAT file path is empty")
        directory = self.ensure_dir(path_components[:-1])
        name = path_components[-1]
        split_long_name(name)
        folded = name.casefold()
        if any(existing.casefold() == folded for existing in directory.children) or any(
            existing.casefold() == folded for existing in directory.files
        ):
            raise ValueError(f"duplicate FAT name: {name!r}")
        directory.files[name] = FileNode(name=name, data=data)

    def directory_size(self, node: DirNode) -> int:
        # Root also stores its volume label; subdirectories store dot and dot-dot.
        entries = 2 if node is self.root else 3  # include the end marker
        entries += sum(vfat_dir_entry_count(name) for name in node.children)
        entries += sum(vfat_dir_entry_count(name) for name in node.files)
        return entries * 32

    def allocate_directory_clusters(self, node: DirNode) -> None:
        node.cluster = self.allocate_chain(self.directory_size(node))
        if node is self.root and node.cluster != FAT32_ROOT_CLUSTER:
            raise AssertionError("FAT32 root directory did not receive cluster 2")
        for name in sorted(node.children):
            self.allocate_directory_clusters(node.children[name])

    def populate_file_data(self, node: DirNode) -> None:
        for name in sorted(node.files):
            file_node = node.files[name]
            if file_node.data:
                file_node.cluster = self.allocate_chain(len(file_node.data))
                self.write_chain(file_node.cluster, file_node.data)
        for name in sorted(node.children):
            self.populate_file_data(node.children[name])

    def write_directory(self, node: DirNode) -> None:
        entries = bytearray()
        used_short_names: set[bytes] = set()
        if node is self.root:
            label = self.label.encode("ascii")[:11].ljust(11, b" ")
            entries.extend(make_dir_entry(label, 0x08, 0, 0))
        else:
            parent_cluster = 0 if node.parent is self.root else node.parent.cluster
            entries.extend(make_dir_entry(b".          ", 0x10, node.cluster, 0))
            entries.extend(make_dir_entry(b"..         ", 0x10, parent_cluster, 0))

        items = []
        for name in sorted(node.children):
            child = node.children[name]
            items.append((name, 0x10, child.cluster, 0))
        for name in sorted(node.files):
            file_node = node.files[name]
            items.append((name, 0x20, file_node.cluster, len(file_node.data)))

        # Literal 8.3 entries cannot be given numeric-tail aliases. Reserve all
        # of them before allocating aliases for entries that carry LFNs.
        encoded_entries: dict[str, bytes] = {}
        for name, attr, cluster, size in items:
            if is_plain_short_name(name):
                encoded_entries[name] = make_vfat_dir_entries(name, attr, cluster, size, used_short_names)
        for name, attr, cluster, size in items:
            if not is_plain_short_name(name):
                encoded_entries[name] = make_vfat_dir_entries(name, attr, cluster, size, used_short_names)
        for name, _, _, _ in items:
            entries.extend(encoded_entries[name])

        entries.extend(b"\x00" * 32)
        if len(entries) != self.directory_size(node):
            raise AssertionError(f"directory size changed while writing {node.name or '/'}")
        self.write_chain(node.cluster, bytes(entries))

        for name in sorted(node.children):
            self.write_directory(node.children[name])

    def finalise(self, hidden_sectors: int) -> bytes:
        self.allocate_directory_clusters(self.root)
        self.populate_file_data(self.root)
        self.write_directory(self.root)

        boot_sector = make_fat32_boot_sector(self.total_sectors, self.sectors_per_cluster, self.sectors_per_fat,
                                             self.label, hidden_sectors)
        free_clusters = self.cluster_count - (self.next_free_cluster - 2)
        fsinfo_sector = make_fat32_fsinfo(self.next_free_cluster, free_clusters)
        self.image[0:BYTES_PER_SECTOR] = boot_sector
        self.image[FAT32_FSINFO_SECTOR * BYTES_PER_SECTOR:(FAT32_FSINFO_SECTOR + 1) * BYTES_PER_SECTOR] = fsinfo_sector
        backup = FAT32_BACKUP_BOOT_SECTOR * BYTES_PER_SECTOR
        self.image[backup:backup + BYTES_PER_SECTOR] = boot_sector
        self.image[backup + BYTES_PER_SECTOR:backup + 2 * BYTES_PER_SECTOR] = fsinfo_sector

        first_fat_offset = FAT32_RESERVED_SECTORS * BYTES_PER_SECTOR
        self.image[first_fat_offset:first_fat_offset + len(self.fat)] = self.fat
        second_fat_offset = first_fat_offset + len(self.fat)
        self.image[second_fat_offset:second_fat_offset + len(self.fat)] = self.fat
        return self.image


def patch_hidden_sectors(volume: bytearray, hidden_sectors: int) -> None:
    volume[28:32] = _le32(hidden_sectors)


def mbr_partition_entry(start_lba: int, sector_count: int, partition_type: int, bootable: bool = False) -> bytes:
    entry = bytearray(16)
    entry[0] = 0x80 if bootable else 0x00
    entry[1:4] = b"\xFF\xFF\xFF"
    entry[4] = partition_type
    entry[5:8] = b"\xFF\xFF\xFF"
    entry[8:12] = _le32(start_lba)
    entry[12:16] = _le32(sector_count)
    return bytes(entry)


def fat32_volume_label(volume: bytes) -> str:
    if len(volume) < BYTES_PER_SECTOR or volume[510:512] != b"\x55\xAA":
        return ""
    try:
        return volume[71:82].decode("ascii", errors="ignore").strip()
    except UnicodeDecodeError:
        return ""


def read_existing_partition_by_label(image_path: Path, label: str, sector_count: int) -> bytes | None:
    if not image_path.exists():
        return None

    try:
        with image_path.open("rb") as existing:
            mbr = existing.read(BYTES_PER_SECTOR)
            if len(mbr) != BYTES_PER_SECTOR or mbr[510:512] != b"\x55\xAA":
                return None

            for index in range(4):
                offset = 446 + index * 16
                part_type = mbr[offset + 4]
                start_lba = struct.unpack_from("<I", mbr, offset + 8)[0]
                part_sectors = struct.unpack_from("<I", mbr, offset + 12)[0]
                if part_type == 0 or start_lba == 0 or part_sectors == 0:
                    continue

                existing.seek(start_lba * BYTES_PER_SECTOR)
                boot_sector = existing.read(BYTES_PER_SECTOR)
                if fat32_volume_label(boot_sector) != label:
                    continue
                if part_sectors != sector_count:
                    print(
                        f"[Tool] Existing {label} partition has {part_sectors} sectors; "
                        f"expected {sector_count}, reinitializing"
                    )
                    return None
                existing.seek(start_lba * BYTES_PER_SECTOR)
                data = existing.read(part_sectors * BYTES_PER_SECTOR)
                if len(data) == part_sectors * BYTES_PER_SECTOR:
                    return data
    except OSError:
        return None

    return None


def read_rootfs(rootfs: Path) -> tuple[dict[tuple[str, ...], bytes], set[tuple[str, ...]]]:
    if not rootfs.is_dir():
        raise SystemExit(f"build_efi_image: rootfs directory not found: {rootfs}")

    files: dict[tuple[str, ...], bytes] = {}
    directories: set[tuple[str, ...]] = set()

    def visit(directory: Path, parent: tuple[str, ...]) -> None:
        for path in sorted(directory.iterdir(), key=lambda item: item.name):
            components = parent + (path.name,)
            if path.is_symlink():
                raise ValueError(f"rootfs contains unsupported symbolic link: {path}")
            if path.is_dir():
                directories.add(components)
                visit(path, components)
            elif path.is_file():
                files[components] = path.read_bytes()
            else:
                raise ValueError(f"rootfs contains unsupported non-regular file: {path}")

    visit(rootfs, ())
    return files, directories


def create_fat_image(output: Path, bootloader: Path, kernel: Path, unifs: Path, label: str,
                     rootfs: Path | None = None) -> None:
    for path in (bootloader, kernel, unifs):
        if not path.is_file():
            raise SystemExit(f"build_efi_image: input not found: {path}")
    files = {
        ("EFI", "BOOT", "BOOTX64.EFI"): bootloader.read_bytes(),
        ("KERNEL.ELF",): kernel.read_bytes(),
        ("UNIFS.IMG",): unifs.read_bytes(),
    }
    directories: set[tuple[str, ...]] = set()
    if rootfs is not None:
        rootfs_files, directories = read_rootfs(rootfs)
        reserved_paths = {fat_path_key(path) for path in files}
        reserved_paths.add(fat_path_key((LIVE_ROOT_MARKER_NAME,)))
        for path, data in rootfs_files.items():
            if fat_path_key(path) in reserved_paths:
                raise ValueError(f"rootfs file conflicts with required live image file: {'/'.join(path)}")
            files[path] = data
        files[(LIVE_ROOT_MARKER_NAME,)] = LIVE_ROOT_MARKER_CONTENT

    image_size = required_fat32_image_size(files, directories, LIVE_ROOT_HEADROOM if rootfs is not None else DEFAULT_HEADROOM)
    builder = Fat32Builder(image_size, label)
    for components in sorted(directories):
        builder.ensure_dir(list(components))
    for components in sorted(files):
        builder.add_file(list(components), files[components])
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(builder.finalise(hidden_sectors=0))
    print(f"[Tool] EFI FAT image created at {output}")


def create_blank_data_volume(size_bytes: int, label: str, hidden_sectors: int) -> bytes:
    size_bytes = align_up(max(size_bytes, MIN_IMAGE_SIZE), BYTES_PER_SECTOR)
    builder = Fat32Builder(size_bytes, label)
    return builder.finalise(hidden_sectors=hidden_sectors)


def create_disk_image(output: Path, fat_image_path: Path, data_size_bytes: int, include_data_partition: bool) -> None:
    if not fat_image_path.is_file():
        raise SystemExit(f"build_efi_image: EFI image not found: {fat_image_path}")
    volume = bytearray(fat_image_path.read_bytes())
    patch_hidden_sectors(volume, DISK_PARTITION_LBA)

    esp_partition_sectors = len(volume) // BYTES_PER_SECTOR
    total_sectors = DISK_PARTITION_LBA + esp_partition_sectors
    data_volume = b""
    data_start_lba = 0
    data_partition_sectors = 0

    if include_data_partition:
        data_size_bytes = align_up(max(data_size_bytes, MIN_IMAGE_SIZE), BYTES_PER_SECTOR)
        data_start_lba = align_up(total_sectors, DISK_ALIGNMENT_SECTORS)
        data_partition_sectors = data_size_bytes // BYTES_PER_SECTOR
        existing_data = read_existing_partition_by_label(output, DATA_VOLUME_LABEL, data_partition_sectors)
        if existing_data is not None:
            data_volume = existing_data
            print(f"[Tool] Preserved existing {DATA_VOLUME_LABEL} partition from {output}")
        else:
            data_volume = create_blank_data_volume(data_size_bytes, DATA_VOLUME_LABEL, data_start_lba)
        total_sectors = data_start_lba + data_partition_sectors

    disk = bytearray(total_sectors * BYTES_PER_SECTOR)

    disk[446:462] = mbr_partition_entry(DISK_PARTITION_LBA, esp_partition_sectors, MBR_PARTITION_TYPE_FAT32_LBA, True)
    if include_data_partition:
        disk[462:478] = mbr_partition_entry(data_start_lba, data_partition_sectors, MBR_PARTITION_TYPE_FAT32_LBA)
    disk[510:512] = b"\x55\xAA"
    esp_start = DISK_PARTITION_LBA * BYTES_PER_SECTOR
    disk[esp_start:esp_start + len(volume)] = volume
    if include_data_partition:
        data_start = data_start_lba * BYTES_PER_SECTOR
        disk[data_start:data_start + len(data_volume)] = data_volume

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(disk)
    if include_data_partition:
        print(
            f"[Tool] EFI disk image created at {output} "
            f"(ESP + {data_partition_sectors * BYTES_PER_SECTOR // (1024 * 1024)} MiB {DATA_VOLUME_LABEL})"
        )
    else:
        print(f"[Tool] EFI disk image created at {output}")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Build uniOS EFI FAT or raw-disk images.")
    parser.add_argument("--mode", choices=("fat", "disk"), required=True)
    parser.add_argument("--bootloader")
    parser.add_argument("--kernel")
    parser.add_argument("--unifs")
    parser.add_argument("--rootfs", help="staged rootfs to add to a FAT image, with LIVE.ROOT")
    parser.add_argument("--efi-image")
    parser.add_argument("--label", default="UNI_OS")
    parser.add_argument("--data-size-mib", type=int, default=DEFAULT_DATA_IMAGE_SIZE // (1024 * 1024))
    parser.add_argument("--no-data-partition", action="store_true")
    parser.add_argument("output")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    output = Path(args.output).resolve()
    if args.mode == "fat":
        if not args.bootloader or not args.kernel or not args.unifs:
            raise ValueError("fat mode requires --bootloader, --kernel, and --unifs")
        label = args.label.upper()
        if not label or any(ord(ch) > 0x7F for ch in label):
            raise ValueError("label must be non-empty ASCII")
        create_fat_image(output, Path(args.bootloader).resolve(), Path(args.kernel).resolve(),
                         Path(args.unifs).resolve(), label,
                         Path(args.rootfs).resolve() if args.rootfs else None)
        return 0

    if args.rootfs:
        raise ValueError("--rootfs is only valid in fat mode")
    if not args.efi_image:
        raise ValueError("disk mode requires --efi-image")
    if args.data_size_mib < 0:
        raise ValueError("--data-size-mib must not be negative")
    create_disk_image(output, Path(args.efi_image).resolve(), args.data_size_mib * 1024 * 1024,
                      not args.no_data_partition)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
