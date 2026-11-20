#!/usr/bin/env python3
"""Preserve a bootable PC raw disk and add large empty FAT16 data partitions."""

import argparse
import os
import shutil
import struct
import sys

SECTOR = 512
HEADS = 16
SPT = 63
ROOT_ENTRIES = 512
ROOT_SECTORS = ROOT_ENTRIES * 32 // SECTOR
SECTORS_PER_CLUSTER = 64  # 32 KiB: DOS/Win95 FAT16's 2 GiB-friendly cluster size


def chs(lba: int) -> bytes:
    cylinder = lba // (HEADS * SPT)
    if cylinder > 1023:
        return bytes((0xFE, 0xFF, 0xFF))
    head = (lba // SPT) % HEADS
    sector = lba % SPT + 1
    return bytes((head, sector | ((cylinder >> 2) & 0xC0), cylinder & 0xFF))


def fat_geometry(total_sectors: int) -> tuple[int, int]:
    fat_sectors = 1
    while True:
        clusters = (total_sectors - (1 + 2 * fat_sectors + ROOT_SECTORS)) // SECTORS_PER_CLUSTER
        needed = ((clusters + 2) * 2 + SECTOR - 1) // SECTOR
        if needed <= fat_sectors:
            break
        fat_sectors = needed
    if not 4085 <= clusters <= 65524:
        raise ValueError(f"partition produces {clusters} clusters, outside FAT16 range")
    return fat_sectors, clusters


def make_boot_sector(start: int, total: int, label: str, serial: int) -> tuple[bytes, int]:
    fat_sectors, _ = fat_geometry(total)
    boot = bytearray(SECTOR)
    boot[0:3] = b"\xEB\x3C\x90"
    boot[3:11] = b"MSDOS5.0"
    struct.pack_into("<H", boot, 11, SECTOR)
    boot[13] = SECTORS_PER_CLUSTER
    struct.pack_into("<H", boot, 14, 1)
    boot[16] = 2
    struct.pack_into("<H", boot, 17, ROOT_ENTRIES)
    struct.pack_into("<H", boot, 19, 0)
    boot[21] = 0xF8
    struct.pack_into("<H", boot, 22, fat_sectors)
    struct.pack_into("<H", boot, 24, SPT)
    struct.pack_into("<H", boot, 26, HEADS)
    struct.pack_into("<I", boot, 28, start)
    struct.pack_into("<I", boot, 32, total)
    boot[36] = 0x80
    boot[38] = 0x29
    struct.pack_into("<I", boot, 39, serial)
    boot[43:54] = label.encode("ascii").ljust(11, b" ")[:11]
    boot[54:62] = b"FAT16   "
    boot[510:512] = b"\x55\xAA"
    return bytes(boot), fat_sectors


def partition_entry(start: int, total: int, part_type: int = 0x0E, lba_field: int | None = None) -> bytes:
    entry = bytearray(16)
    entry[0] = 0x00
    entry[1:4] = chs(start)
    entry[4] = part_type
    entry[5:8] = chs(start + total - 1)
    struct.pack_into("<II", entry, 8, start if lba_field is None else lba_field, total)
    return bytes(entry)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", help="existing bootable raw disk")
    parser.add_argument("destination", help="new sparse raw disk (must not exist)")
    parser.add_argument("--partitions", type=int, default=2, choices=(1, 2, 3))
    parser.add_argument("--partition-mib", type=int, default=2047)
    args = parser.parse_args()

    if os.path.exists(args.destination):
        print(f"destination already exists: {args.destination}", file=sys.stderr)
        return 2
    source_size = os.path.getsize(args.source)
    if source_size < SECTOR or source_size % SECTOR:
        print("source is not a sector-aligned raw disk", file=sys.stderr)
        return 2
    with open(args.source, "rb") as src:
        mbr = bytearray(src.read(SECTOR))
    if mbr[510:512] != b"\x55\xAA":
        print("source has no MBR signature", file=sys.stderr)
        return 2
    used = [mbr[0x1BE + i * 16 + 4] != 0 for i in range(4)]
    free_slots = [i for i, present in enumerate(used) if not present]
    if not free_slots:
        print("no free primary partition-table slot for an extended partition", file=sys.stderr)
        return 2

    # The preserved source partition may have come from a legacy 15-head/17-sector disk. This
    # expanded image is exposed as 16/63 LBA geometry, so keep its authoritative LBA fields but
    # normalize the advisory CHS fields to prevent DOS from reporting a suspect partition table.
    for i, present in enumerate(used):
        if not present:
            continue
        off = 0x1BE + i * 16
        start, total = struct.unpack_from("<II", mbr, off + 8)
        mbr[off + 1:off + 4] = chs(start)
        mbr[off + 5:off + 8] = chs(start + total - 1)

    partition_sectors = args.partition_mib * 2048
    fat_geometry(partition_sectors)
    extended_start = (source_size // SECTOR + SPT - 1) // SPT * SPT
    next_ebr = extended_start
    layout = []
    for n in range(args.partitions):
        start = next_ebr + SPT
        layout.append((next_ebr, start, partition_sectors, f"GAMES_{chr(ord('D') + n)}", 0x454D5500 + n))
        next_ebr = (start + partition_sectors + SPT - 1) // SPT * SPT
    disk_end = next_ebr
    extended_total = disk_end - extended_start
    mbr[0x1BE + free_slots[0] * 16:0x1BE + (free_slots[0] + 1) * 16] = partition_entry(
        extended_start, extended_total, 0x0F)

    try:
        shutil.copyfile(args.source, args.destination)
        with open(args.destination, "r+b") as out:
            out.truncate(disk_end * SECTOR)  # sparse on APFS/NTFS/ext4
            for index, (ebr_sector, start, total, label, serial) in enumerate(layout):
                ebr = bytearray(SECTOR)
                ebr[0x1BE:0x1CE] = partition_entry(start, total, 0x0E, start - ebr_sector)
                if index + 1 < len(layout):
                    next_sector = layout[index + 1][0]
                    ebr[0x1CE:0x1DE] = partition_entry(
                        next_sector, disk_end - next_sector, 0x0F, next_sector - extended_start)
                ebr[510:512] = b"\x55\xAA"
                out.seek(ebr_sector * SECTOR)
                out.write(ebr)
                boot, fat_sectors = make_boot_sector(start, total, label, serial)
                out.seek(start * SECTOR)
                out.write(boot)
                fat = bytearray(fat_sectors * SECTOR)
                fat[0:4] = b"\xF8\xFF\xFF\xFF"
                out.write(fat)
                out.write(fat)
                root = bytearray(ROOT_SECTORS * SECTOR)
                root[0:11] = label.encode("ascii").ljust(11, b" ")[:11]
                root[11] = 0x08
                out.write(root)
            out.seek(0)
            out.write(mbr)
            out.flush()
            os.fsync(out.fileno())
    except Exception:
        try:
            os.unlink(args.destination)
        except OSError:
            pass
        raise

    print(f"created {args.destination}: {disk_end * SECTOR / (1024**3):.2f} GiB apparent")
    for _, start, total, label, _ in layout:
        print(f"  {label}: LBA {start}, {total * SECTOR / (1024**3):.2f} GiB FAT16")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
