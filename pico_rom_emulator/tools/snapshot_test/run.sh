#!/usr/bin/env bash
# Build a Pico card holding a rosco disk image, run snapshot_test on it, then
# check that the saved snapshot and the restored image hold the same
# filesystem as the original. Needs mtools, dosfstools and sfdisk.
set -euo pipefail
cd "$(dirname "$0")"
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
OFF=2048

# A 64 MB rosco image like the real one: MBR, FAT16 partition at 1 MB, files
# of mixed sizes, a subdirectory, and deleted files leaving free holes.
dd if=/dev/zero of="$W/disk.img" bs=1M count=64 status=none
echo "$OFF,,6" | sfdisk -q "$W/disk.img"
mkfs.fat -F 16 --offset $OFF "$W/disk.img" >/dev/null
P="$W/disk.img@@$((OFF * 512))"
mkdir "$W/src" "$W/src/SUB"
for i in 1 2 3 4 5 6 7 8; do head -c $((i * 37000 + i)) /dev/urandom > "$W/src/F$i.BIN"; done
head -c 3000000 /dev/urandom > "$W/src/SUB/BIG.BIN"; echo hi > "$W/src/SUB/HI.TXT"
mcopy -i "$P" "$W/src/F1.BIN" "$W/src/F2.BIN" "$W/src/F3.BIN" "$W/src/F4.BIN" ::
mmd -i "$P" ::SUB; mcopy -i "$P" "$W/src/SUB/BIG.BIN" "$W/src/SUB/HI.TXT" ::SUB
mdel -i "$P" ::F2.BIN ::F3.BIN; rm "$W/src/F2.BIN" "$W/src/F3.BIN"
mcopy -i "$P" "$W/src/F5.BIN" "$W/src/F6.BIN" "$W/src/F7.BIN" "$W/src/F8.BIN" ::

# The Pico's own card. Fill it with a pattern first, so a skipped block that
# mattered would show up as garbage rather than as conveniently zeroed space.
head -c $((320 * 1024 * 1024)) /dev/urandom > card.bin
mkfs.fat -F 32 card.bin >/dev/null
mmd -i card.bin ::rosco
mcopy -i card.bin "$W/disk.img" ::rosco/disk.img

./snapshot_test card.bin

check() {   # $1: path on the card
    mcopy -i card.bin "::$1" "$W/out.img"
    dd if="$W/out.img" of="$W/part.img" bs=512 skip=$OFF status=none
    fsck.fat -n "$W/part.img" >/dev/null || { echo "FAIL fsck $1"; exit 1; }
    rm -rf "$W/tree"; mkdir "$W/tree"
    mcopy -s -i "$W/part.img" "::*" "$W/tree/"
    diff -r "$W/src" "$W/tree" >/dev/null || { echo "FAIL contents of $1"; diff -r "$W/src" "$W/tree" | head; exit 1; }
    cmp -n $((OFF * 512)) "$W/out.img" "$W/disk.img" || { echo "FAIL MBR/gap of $1"; exit 1; }
    echo "  ok    $1: fsck clean, every file identical, MBR and gap identical"
}
echo "copies"
check rosco/snap/t1.img
check rosco/disk.new
echo "run.sh: all ok"
