#!/usr/bin/env bash
#
# mkimage.sh — build a disk image for rosco to see through the SD emulator.
#
#   ./mkimage.sh disk.img 64 [files-to-copy ...]
#
# Produces a partitioned FAT16/FAT32 image, populated, and verified against
# both consumers' rules by check_image.py.
#
# No root required: sfdisk writes the partition table into a plain file and
# mtools formats and populates the partition through an @@offset, so there is
# no loop device and no mount.
#
# Why partitioned rather than a bare mkfs.vfat image: rosco's fat_io_lib reads
# the partition type byte at 0x1C2, and its fallback branch treats ANY value
# <= 0x06 as a partition. On an unpartitioned image that byte lands in boot
# code, so it usually reads 0x00 and works — until some mkfs puts something
# else there and rosco silently reads a garbage LBA. A real partition table
# makes it explicit, and matches what a real SD card looks like anyway.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"

IMG="${1:?usage: mkimage.sh <image> <size-MB> [files...]}"
SIZE_MB="${2:?usage: mkimage.sh <image> <size-MB> [files...]}"
shift 2

# The emulator advertises capacity through a CSD v2, whose granularity is
# 512KB, so whole megabytes are always safe and anything else may lose a tail.
if [ "$SIZE_MB" -lt 1 ]; then
    echo "size must be at least 1 MB (a CSD v2 cannot express less than 512KB)" >&2
    exit 1
fi

# Partition starts at sector 2048 (1 MB), the modern alignment convention.
PART_START=2048
TOTAL_SECTORS=$(( SIZE_MB * 1024 * 2 ))
PART_SECTORS=$(( TOTAL_SECTORS - PART_START ))

# FAT16 up to 2 GB, FAT32 above. Type 0x0E is FAT16 LBA, 0x0C is FAT32 LBA;
# both are in the set rosco recognises explicitly.
if [ "$SIZE_MB" -le 2048 ]; then
    PART_TYPE=0e
    MFORMAT_FS=()
    FS_NAME="FAT16"
else
    PART_TYPE=0c
    MFORMAT_FS=(-F)
    FS_NAME="FAT32"
fi

echo "building $IMG: ${SIZE_MB} MB, $FS_NAME, partition type 0x${PART_TYPE}"

rm -f "$IMG"
dd if=/dev/zero of="$IMG" bs=1M count="$SIZE_MB" status=none

printf 'label: dos\nstart=%s, size=%s, type=%s\n' \
    "$PART_START" "$PART_SECTORS" "$PART_TYPE" | sfdisk -q "$IMG" >/dev/null

OFFSET=$(( PART_START * 512 ))
mformat -i "${IMG}@@${OFFSET}" -T "$PART_SECTORS" "${MFORMAT_FS[@]}" -v ROSCO ::

if [ "$#" -gt 0 ]; then
    echo "copying $# item(s)"
    for f in "$@"; do
        mcopy -s -i "${IMG}@@${OFFSET}" "$f" ::/
    done
fi

echo
echo "contents:"
mdir -i "${IMG}@@${OFFSET}" ::/

echo
"$HERE/check_image.py" "$IMG"
