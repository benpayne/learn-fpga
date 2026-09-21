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

usage() {
    cat >&2 <<USAGE
usage: mkimage.sh <image> <size-MB> [files-or-dirs...]

  <image>     output file, e.g. disk.img
  <size-MB>   a plain integer number of megabytes: 64, not 64M and not 64MB
  [files...]  copied into the root of the image; a directory is copied whole,
              so use dir/* to copy its contents into the root instead

examples:
  mkimage.sh disk.img 64 /media/you/CARD/*
  mkimage.sh disk.img 128 kernel.bin programs/
USAGE
    exit 1
}

[ "$#" -ge 2 ] || usage

IMG="$1"
SIZE_MB="$2"
shift 2

# Validate before any arithmetic. Bash's $(( )) on a non-number produces a
# cascade of "invalid arithmetic operator" and "unbound variable" noise that
# says nothing about what the user actually got wrong — and "64M" instead of
# "64" is an easy thing to type.
case "$SIZE_MB" in
    ''|*[!0-9]*)
        echo "error: size must be a plain integer number of MB, got '$SIZE_MB'" >&2
        echo "       use 64, not 64M or 64MB or 64mb" >&2
        exit 1
        ;;
esac

if [ -d "$IMG" ]; then
    echo "error: '$IMG' is a directory — the image filename comes first," >&2
    echo "       then the size: mkimage.sh <image> <size-MB> [files...]" >&2
    exit 1
fi

# FAT16 needs the cluster count to land between 4085 and 65524. Below roughly
# 4MB there is no cluster size that gets there and mformat drops to FAT12,
# which fat_io_lib does not support — so the image would build cleanly and then
# fail on rosco. Refuse it here instead.
if [ "$SIZE_MB" -lt 4 ]; then
    echo "error: ${SIZE_MB}MB is too small; below ~4MB the filesystem comes out" >&2
    echo "       as FAT12, which rosco's fat_io_lib cannot read. Use 4 or more." >&2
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
    FS_NAME="FAT16"

    # Pick the smallest power-of-two cluster size that keeps the cluster count
    # under the 65525 FAT32 threshold. Left to itself mformat will happily
    # choose a cluster size that puts a small volume into FAT12 territory,
    # which builds fine and then fails on rosco.
    SEC_PER_CLUS=1
    while [ $(( PART_SECTORS / SEC_PER_CLUS )) -ge 65525 ]; do
        SEC_PER_CLUS=$(( SEC_PER_CLUS * 2 ))
    done
    MFORMAT_FS=(-c "$SEC_PER_CLUS")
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
