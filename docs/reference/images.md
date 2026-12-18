# Boot Images

The build produces standard and live images. Standard images boot the RAM-backed UNIFS root. Live images boot a writable FAT32 root that remains accessible to other operating systems.

| Image | Purpose |
| --- | --- |
| `efi.img` | FAT32 EFI system partition containing the bootloader, kernel, and UNIFS image |
| `boot.img` | Raw MBR disk with the standard ESP and a separate persistent `UNI_DATA` partition |
| `uniOS.iso` | UEFI-bootable ISO9660 using `efi.img` for El Torito boot |
| `efi-live.img` | FAT32 EFI partition containing the complete writable root filesystem and boot payloads |
| `boot-live.img` | Raw MBR USB disk containing the live FAT32 partition |

Build the standard disk and ISO with `meson compile -C build/debug boot-disk iso`. Build the live USB image with `meson compile -C build/debug boot-live`; `efi-live` builds only its partition image.

## efi.img: Standard EFI System Partition

`tools/build_efi_image.py --mode fat` writes a FAT32 volume with a pure-Python writer.

- Contents: `EFI/BOOT/BOOTX64.EFI`, `KERNEL.ELF`, `UNIFS.IMG`.
- Size: enough for all payloads and directory storage plus at least 4 MiB of free data-space headroom, with a 64 MiB minimum.
- Geometry: 512-byte sectors, 32 reserved sectors, FSInfo at sector 1, backup boot sector at 6, 2 FATs, root cluster 2, media descriptor `0xF8`.
- Label `UNI_OS`, volume serial `0x554E694F`, OEM name `uniOSEFI`.
- Cluster size prefers 8 sectors (4 KiB), then 4, 2, or 1 sector as needed to retain at least 65525 clusters. This avoids unnecessary small-device transactions while preserving a valid FAT32 layout on small images.

The writer supports VFAT long names, deterministic short-name aliases, empty files and directories, and multi-cluster directories. Its host-side tests also check the image with independent FAT tools when `fsck.fat` and `mtools` are installed.

## boot.img: Standard Disk Image

`--mode disk` wraps `efi.img` in an MBR-partitioned raw disk:

| Partition | Type | Contents |
| --- | --- | --- |
| 1 (LBA 2048, bootable) | `0x0C` FAT32 LBA | The ESP image; the BPB hidden-sectors field is patched to 2048 |
| 2 (aligned to 2048) | `0x0C` FAT32 LBA | Writable data volume labeled `UNI_DATA`, default 128 MiB |

The data partition is preserved byte-for-byte across rebuilds when an existing `boot.img` already contains a `UNI_DATA` partition of the same sector count, so settings and user files survive `meson compile`. `--no-data-partition` disables it.

For real hardware, write `boot.img` to a USB drive as a raw disk image. The kernel mounts the first suitable FAT32 volume at `/data` (see [Filesystems](filesystems.md)).

## efi-live.img and boot-live.img: Persistent Live USB

Passing `--rootfs <staged-rootfs>` to fat mode copies the complete staged root filesystem onto the ESP and adds a regular `/LIVE.ROOT` marker containing `uniOS live root v1`. The boot files remain present, including `UNIFS.IMG` as a fallback payload.

At startup the kernel scans FAT32 volumes for that exact marker signature and a usable executable `/bin/init.elf`. A valid marked volume becomes the actual root filesystem instead of UNIFS. Root writes go to FAT32 rather than to a volatile overlay. The live root is not selected from a label or filename alone, so an ordinary `UNI_OS` boot partition or an unrelated file named `LIVE.ROOT` keeps the standard UNIFS behavior.

`boot-live.img` contains one bootable FAT32 LBA partition starting at LBA 2048. Live sizing reserves at least 128 MiB of free data space beyond all files and directory chains so the system remains writable during normal use and regression tests. It deliberately has no separate `UNI_DATA` partition:

- `/data` is a storage-guarded alias of the live root's `/data` directory.
- `/Users` retains the usual alias to `/data/Users`, with `/Users/root` and its standard folders.
- The live device is excluded from the separate data-volume and removable-volume mount passes.
- Settings, home files, and other root changes persist on the same externally readable FAT32 partition.

All live files use ordinary FAT directory entries and independent cluster chains. No uniOS-specific hard-link attributes or cross-linked chains are needed. Windows, Linux, macOS, `fsck.fat`, and `mtools` can inspect the volume using their normal FAT32 support. FAT32 does not store Unix owners or general mode bits; uniOS retains its documented FAT permission and execution behavior rather than claiming Unix metadata persistence.

A rebuild recreates `boot-live.img`. Unlike the standard image's separate `UNI_DATA` partition, live-root contents are not carried into a new image automatically. Back up or copy an image that contains changes before replacing it.

Run the live disk through IDE with `run-live`, or attach it as an emulated USB storage device with `run-live-usb`. Add `-serial` or `-headless` to those target names for the corresponding console mode.

> [!CAUTION]
> Writing `boot.img` or `boot-live.img` to a USB drive overwrites the target's partition table and existing data. Double-check the device before flashing it.

## uniOS.iso

`tools/create_iso.py` writes ISO9660 with 2048-byte sectors and a fixed layout (system area, PVD at sector 16, descriptors, path tables, boot catalog at 21, root directory, then file extents).

- El Torito boot catalog with platform ID `0xEF` (EFI); the boot image is the entire `efi.img`, which firmware mounts as the ESP.
- Visible tree: `/EFI/BOOT/BOOTX64.EFI;1`, `/KERNEL.ELF;1`, `/UNIFS.IMG;1`.
- Timestamps honor `SOURCE_DATE_EPOCH` for reproducible builds.
- The ISO has no `UNI_DATA` partition; persistence requires a reachable `UNI_DATA` volume on another disk. With none attached, `/Users/root` and its eight standard folders still exist in the volatile RAM overlay and are reseeded on each boot.

## unifs.img: Standard Root Filesystem

`tools/mkunifs.py` packs the staged build rootfs into the uniFS image format:

- 16-byte header: magic `UNIFS v1` + entry count.
- Up to 256 entries of 80 bytes: NUL-terminated path (max 63 bytes), absolute data offset, size. Directories are entries whose path ends in `/`.
- Entries are sorted for deterministic images; file data follows the table.

The staged rootfs is the authored `rootfs/` plus build overlays: every app ELF as `/bin/<name>.elf` and `/bin/<name>`, and generated assets. Both spellings share one content payload. The image is mounted read-only at `/`; writes are shadowed into a volatile RAM overlay. See [Filesystems](filesystems.md).

## ESP Boot Alone

`efi.img` can be booted directly from emulated USB media with the `run-qemu-esp-usb` targets, which is useful for testing removable-boot paths without a partition table. A live ESP can likewise be attached directly by using `efi-live.img` as the USB drive image.
