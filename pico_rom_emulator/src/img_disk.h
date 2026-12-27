/*
 * img_disk.h — expose the disk image as a FatFs block device (drive 1).
 *
 * The image is a file on the Pico's own FAT volume (drive 0). Reading it the
 * obvious way — f_read on drive 0 — cannot be used to back a second FatFs
 * volume, because FatFs would then be re-entered while already inside a call
 * for drive 1, and it is built here with FF_FS_REENTRANT = 0.
 *
 * So the file is resolved to ABSOLUTE SD SECTORS exactly once, at attach time,
 * using the cluster chain FatFs already knows about. After that, reads and
 * writes of the image go straight to the SD driver via disk_read/disk_write on
 * drive 0, and FatFs is never re-entered. Mounting "1:" then gives full FatFs
 * semantics inside the image — create, delete, mkdir, rename — without a
 * hand-written FAT writer.
 *
 * This also takes FatFs out of the emulator's hot path: serving a block to
 * rosco becomes a direct sector read instead of an f_read.
 *
 * Requirement: the image must occupy one contiguous run of clusters. That is
 * the normal case for a large file copied onto a mostly empty card, and it is
 * verified at attach time rather than assumed.
 */

#ifndef IMG_DISK_H
#define IMG_DISK_H

#include <stdbool.h>
#include <stdint.h>

/* FatFs drive number for the image. FF_VOLUMES must be >= 2. */
#define IMG_DISK_PDRV 1
#define IMG_DISK_PATH "1:"

typedef enum {
    IMG_DISK_OK = 0,
    IMG_DISK_ERR_NO_CARD,      /* drive 0 is not mounted */
    IMG_DISK_ERR_OPEN,         /* the image file could not be opened */
    IMG_DISK_ERR_SIZE,         /* not a whole number of 512-byte blocks */
    IMG_DISK_ERR_FRAGMENTED,   /* the file is not one contiguous run */
    IMG_DISK_ERR_GEOMETRY,     /* the volume's own layout made no sense */
} img_disk_status_t;

/*
 * Resolve `path` on drive 0 to absolute sectors and make it available as
 * drive IMG_DISK_PDRV. Does not mount a filesystem — call f_mount("1:") after.
 */
img_disk_status_t img_disk_attach(const char *path);

void img_disk_detach(void);

bool     img_disk_attached(void);
uint32_t img_disk_block_count(void);
uint32_t img_disk_first_sector(void);   /* absolute sector on the SD card */

const char *img_disk_strerror(img_disk_status_t st);

/*
 * Raw block access, bypassing FatFs entirely. The emulator serves rosco
 * through these.
 */
bool img_disk_read(uint32_t block, uint8_t *dst, uint32_t count);
bool img_disk_write(uint32_t block, const uint8_t *src, uint32_t count);

/* Changes whenever the image is written, attached or detached. */
uint32_t img_disk_generation(void);

#endif /* IMG_DISK_H */
