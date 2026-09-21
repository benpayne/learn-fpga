#!/usr/bin/env python3
"""
check_image.py — validate a disk image against what BOTH readers require.

Two independent consumers have to be satisfied and they care about different
things, so an image that looks fine in a desktop file manager can still fail:

  * the emulator (sd_emu/sd_image) needs a size that a CSD v2 can express:
    at least 512KB and a multiple of 512KB, or the capacity it advertises will
    not match what it can serve.

  * rosco's fat_io_lib needs sector 0 to lead it to a FAT16/FAT32 boot sector.
    Its fatfs_init() is reimplemented below exactly, including the branch that
    treats ANY partition type byte <= 0x06 as a partition — which is what makes
    an unpartitioned image a gamble rather than a choice.

Usage: check_image.py disk.img
"""

import struct
import sys

SECTOR = 512
UNIT_BLOCKS = 1024          # 512KB, the CSD v2 capacity granularity
SIG_POS = 0x1FE
PART1_TYPE = 0x1C2          # PARTITION1_TYPECODE_LOCATION
PART1_LBA = 0x1C6           # PARTITION1_LBA_BEGIN_LOCATION

problems = []
notes = []


def fail(msg):
    problems.append(msg)


def note(msg):
    notes.append(msg)


def rosco_valid_partition(type_code):
    """fat_access.c fatfs_init(), transcribed switch for switch."""
    if type_code in (0x0B, 0x06, 0x0C, 0x0E, 0x0F, 0x05):
        return True
    if type_code == 0x00:
        return False
    return type_code <= 0x06


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2

    path = sys.argv[1]
    with open(path, "rb") as f:
        data = f.read()

    size = len(data)
    blocks = size // SECTOR
    print(f"image:  {path}")
    print(f"size:   {size} bytes = {blocks} blocks = {size/1048576:.2f} MB")

    # ---- emulator constraints -------------------------------------------
    if size % SECTOR:
        fail(f"size is not a whole number of 512-byte blocks "
             f"({size % SECTOR} bytes over); sd_image_open() refuses this")
    if blocks < UNIT_BLOCKS:
        fail("image is under 512KB; a CSD v2 cannot express a capacity that "
             "small, so sd_image_open() refuses it")
    elif blocks % UNIT_BLOCKS:
        tail = blocks % UNIT_BLOCKS
        fail(f"size is not a multiple of 512KB; the last {tail} blocks "
             f"({tail*SECTOR} bytes) would never be served")

    # ---- rosco: sector 0 -------------------------------------------------
    if len(data) < SECTOR:
        fail("image is smaller than one sector; nothing further to check")
        report()
        return 1

    sig = struct.unpack_from("<H", data, SIG_POS)[0]
    if sig != 0xAA55:
        fail(f"no 0x55AA signature at 0x1FE (found 0x{sig:04X}); rosco's "
             f"fatfs_init() returns FAT_INIT_INVALID_SIGNATURE")
        report()
        return 1

    type_code = data[PART1_TYPE]
    valid = rosco_valid_partition(type_code)
    lba_begin = struct.unpack_from("<I", data, PART1_LBA)[0] if valid else 0

    print(f"0x1C2:  0x{type_code:02X} -> rosco reads this as "
          f"{'a partition table' if valid else 'an unpartitioned volume'}")
    print(f"lba:    filesystem starts at sector {lba_begin}")

    if valid and type_code not in (0x0B, 0x06, 0x0C, 0x0E, 0x0F, 0x05):
        fail(f"type byte 0x{type_code:02X} is not a real FAT partition type, "
             f"but rosco's `<= 0x06` fallback treats it as one and will read "
             f"an LBA of {lba_begin} out of what is probably boot code. "
             f"Partition the image properly.")

    if not valid:
        note("unpartitioned layout works only because byte 0x1C2 happens to "
             "be zero. A different mkfs could put 0x01-0x06 there and rosco "
             "would silently misread it. Partitioning removes the gamble.")

    # ---- rosco: the boot sector it will actually land on ------------------
    off = lba_begin * SECTOR
    if off + SECTOR > len(data):
        fail(f"filesystem LBA {lba_begin} is past the end of the image")
        report()
        return 1

    bs = data[off:off + SECTOR]

    bytes_per_sec = struct.unpack_from("<H", bs, 0x0B)[0]
    if bytes_per_sec != SECTOR:
        fail(f"bytes-per-sector at the boot sector is {bytes_per_sec}, not "
             f"512; rosco returns FAT_INIT_INVALID_SECTOR_SIZE")
        report()
        return 1

    if bs[0x03:0x0B] == b"EXFAT   ":
        fail("this is exFAT. rosco's fat_io_lib does FAT16/FAT32 only. "
             "(The Pico's own card may be exFAT — that is unrelated and fine.)")
        report()
        return 1

    sec_per_clus = bs[0x0D]
    reserved = struct.unpack_from("<H", bs, 0x0E)[0]
    num_fats = bs[0x10]
    root_entries = struct.unpack_from("<H", bs, 0x11)[0]
    fatsz16 = struct.unpack_from("<H", bs, 0x16)[0]
    tot16 = struct.unpack_from("<H", bs, 0x13)[0]
    tot32 = struct.unpack_from("<I", bs, 0x20)[0]
    fatsz32 = struct.unpack_from("<I", bs, 0x24)[0]

    fat_sectors = fatsz16 if fatsz16 else fatsz32
    total = tot16 if tot16 else tot32

    if sec_per_clus == 0 or num_fats == 0 or fat_sectors == 0 or total == 0:
        fail("the boot sector's BPB is not sane (a zero in sectors/cluster, "
             "FAT count, FAT size or total sectors) — is this really a FAT "
             "filesystem?")
        report()
        return 1

    # rosco's own FAT type determination
    root_dir_sectors = ((root_entries * 32) + (SECTOR - 1)) // SECTOR
    data_sectors = total - (reserved + (num_fats * fat_sectors) + root_dir_sectors)
    clusters = data_sectors // sec_per_clus

    if clusters < 4085:
        fat_type = "FAT12"
    elif clusters < 65525:
        fat_type = "FAT16"
    else:
        fat_type = "FAT32"

    print(f"fs:     {fat_type}, {clusters} clusters, "
          f"{sec_per_clus} sectors/cluster, {num_fats} FATs")

    if fat_type == "FAT12":
        fail("FAT12. fat_io_lib supports FAT16 and FAT32; reformat larger or "
             "force -F 16.")

    if lba_begin + total > blocks:
        fail(f"the filesystem claims {total} sectors starting at {lba_begin}, "
             f"which runs {lba_begin + total - blocks} sectors past the end "
             f"of the image")

    report()
    return 1 if problems else 0


def report():
    print()
    for n in notes:
        print(f"note: {n}")
    if problems:
        print(f"\n{len(problems)} problem(s):")
        for p in problems:
            print(f"  - {p}")
    else:
        print("OK — satisfies both the emulator's sizing rules and rosco's "
              "fatfs_init().")


if __name__ == "__main__":
    sys.exit(main())
