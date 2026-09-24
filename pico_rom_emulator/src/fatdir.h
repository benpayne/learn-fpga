/*
 * fatdir.h — read a FAT16/FAT32 directory out of a raw disk image.
 *
 * Used to show what is inside the image the emulator serves, so the web UI can
 * list the files rosco will see rather than just reporting that an image is
 * loaded.
 *
 * Standalone on purpose. The obvious alternative was to mount the image as a
 * second FatFs volume (FF_VOLUMES is 2), but reading that volume would call
 * back into f_read() on the volume the image file itself lives on — nested
 * calls into a library built with FF_FS_REENTRANT = 0. This parser reads
 * blocks through a callback instead and shares no state with FatFs.
 *
 * Like sd_emu.c it has no Pico SDK dependency, so it can be run on a host
 * against a real image file.
 */

#ifndef FATDIR_H
#define FATDIR_H

#include <stdbool.h>
#include <stdint.h>

/* Reads one 512-byte block of the image. Same shape as sd_emu_read_block_fn,
 * so sd_image_read_block() plugs straight in. */
typedef bool (*fatdir_read_fn)(uint32_t block, uint8_t *dst, void *ctx);

#define FATDIR_NAME_MAX 64

typedef struct {
    char     name[FATDIR_NAME_MAX];  /* long name if present, else 8.3 */
    char     shortname[13];          /* 8.3, which is what rosco will see */
    uint32_t size;
    bool     is_dir;
    uint8_t  attr;    /* raw attribute byte: RO 0x01, HIDDEN 0x02, SYSTEM 0x04,
                       * VOL 0x08, DIR 0x10, ARCHIVE 0x20. Exposed because a
                       * host may skip entries with HIDDEN or SYSTEM set, which
                       * looks exactly like a missing file. */
} fatdir_entry_t;

typedef enum {
    FATDIR_OK = 0,
    FATDIR_ERR_READ       = -1,  /* the block callback failed */
    FATDIR_ERR_SIGNATURE  = -2,  /* no 0x55AA where one is required */
    FATDIR_ERR_NOT_FAT    = -3,  /* BPB does not describe a FAT volume */
    FATDIR_ERR_SECTORSIZE = -4,  /* bytes-per-sector is not 512 */
    FATDIR_ERR_EXFAT      = -5,  /* exFAT: not FAT16/FAT32 */
} fatdir_status_t;

typedef struct {
    uint32_t lba_begin;       /* first sector of the filesystem */
    uint32_t total_sectors;
    uint32_t clusters;
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint8_t  num_fats;
    int      fat_bits;        /* 12, 16 or 32 */
} fatdir_info_t;

/*
 * Parse the volume and list its root directory.
 *
 * Returns the number of entries written to `out` (which may be fewer than the
 * directory holds, if `max` is reached), or a negative fatdir_status_t.
 * `info` is filled in whenever the volume parsed, even if listing was capped;
 * pass NULL if not wanted.
 */
int fatdir_list_root(fatdir_read_fn read, void *ctx,
                     fatdir_entry_t *out, int max,
                     fatdir_info_t *info);

const char *fatdir_strerror(int status);

#endif /* FATDIR_H */
