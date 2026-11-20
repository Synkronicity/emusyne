#!/usr/bin/env python3
"""Normalize a raw DOS disk's partition IDs and CHS fields for LBA-aware 16/63 geometry."""

import argparse
import os
import struct

SECTOR = 512
TABLE = 0x1BE
HEADS = 16
SPT = 63


def entry(sector: bytearray, slot: int) -> memoryview:
    start = TABLE + slot * 16
    return memoryview(sector)[start:start + 16]


def lba_start(part: memoryview) -> int:
    return struct.unpack_from("<I", part, 8)[0]

def sector_count(part: memoryview) -> int:
    return struct.unpack_from("<I", part, 12)[0]


def chs(lba: int) -> bytes:
    cylinder = lba // (HEADS * SPT)
    if cylinder > 1023:
        return bytes((0xFE, 0xFF, 0xFF))
    head = (lba // SPT) % HEADS
    sector = lba % SPT + 1
    return bytes((head, sector | ((cylinder >> 2) & 0xC0), cylinder & 0xFF))


def read_sector(disk, lba: int) -> bytearray:
    disk.seek(lba * SECTOR)
    data = bytearray(disk.read(SECTOR))
    if len(data) != SECTOR or data[510:512] != b"\x55\xAA":
        raise ValueError(f"LBA {lba} is not a valid DOS partition-table sector")
    return data


def write_sector(disk, lba: int, data: bytearray) -> None:
    disk.seek(lba * SECTOR)
    disk.write(data)


def convert_type(part: memoryview) -> bool:
    if part[4] == 0x06:
        part[4] = 0x0E
        return True
    if part[4] == 0x05:
        part[4] = 0x0F
        return True
    return False


def normalize_chs(part: memoryview, absolute_start: int) -> bool:
    total = sector_count(part)
    if part[4] == 0 or total == 0:
        return False
    start = chs(absolute_start)
    end = chs(absolute_start + total - 1)
    if bytes(part[1:4]) == start and bytes(part[5:8]) == end:
        return False
    part[1:4] = start
    part[5:8] = end
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()

    mode = "rb" if args.dry_run else "r+b"
    changed: list[str] = []
    with open(args.image, mode) as disk:
        mbr = read_sector(disk, 0)
        extended_base = 0
        for slot in range(4):
            part = entry(mbr, slot)
            old = part[4]
            if old in (0x05, 0x0F):
                extended_base = lba_start(part)
            if convert_type(part):
                changed.append(f"LBA 0 entry {slot + 1}: type {old:02X} -> {part[4]:02X}")
            if normalize_chs(part, lba_start(part)):
                changed.append(f"LBA 0 entry {slot + 1}: normalized CHS")
        if not args.dry_run and changed:
            write_sector(disk, 0, mbr)

        ebr_lba = extended_base
        visited: set[int] = set()
        while ebr_lba:
            if ebr_lba in visited:
                raise ValueError("loop in extended partition chain")
            visited.add(ebr_lba)
            ebr = read_sector(disk, ebr_lba)
            sector_changed = False
            for slot in range(2):
                part = entry(ebr, slot)
                old = part[4]
                if convert_type(part):
                    changed.append(f"LBA {ebr_lba} entry {slot + 1}: type {old:02X} -> {part[4]:02X}")
                    sector_changed = True
                relative_start = lba_start(part)
                absolute_start = (ebr_lba if slot == 0 else extended_base) + relative_start
                if normalize_chs(part, absolute_start):
                    changed.append(f"LBA {ebr_lba} entry {slot + 1}: normalized CHS")
                    sector_changed = True
            link = entry(ebr, 1)
            next_rel = lba_start(link) if link[4] in (0x05, 0x0F) else 0
            if not args.dry_run and sector_changed:
                write_sector(disk, ebr_lba, ebr)
            ebr_lba = extended_base + next_rel if next_rel else 0

        if not args.dry_run:
            disk.flush()
            os.fsync(disk.fileno())

    for message in changed:
        print(message)
    if not changed:
        print("already uses LBA partition IDs")
    elif args.dry_run:
        print("dry run; image unchanged")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
