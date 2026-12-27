/*
 * img_disk.c — the disk image as a FatFs block device (drive 1).
 *
 * See img_disk.h for why this exists rather than backing drive 1 with f_read.
 *
 * Contiguity is checked with FatFs's fast-seek link map (FF_USE_FASTSEEK = 1),
 * which hands back the file's extent list in one pass instead of walking the
 * FAT cluster by cluster. A single extent means the file is contiguous and the
 * whole image maps with one addition.
 */

#include "img_disk.h"

#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "diskio.h"

/* Link map for f_lseek's fast-seek mode. Entry 0 holds the table size; each
 * extent then takes two DWORDs. A contiguous file needs one extent, so this is
 * far larger than required — the surplus is what lets us TELL that a file is
 * fragmented instead of just failing. */
#define LINKMAP_ENTRIES 64

static bool     attached = false;
static uint32_t first_sector = 0;   /* absolute LBA on the SD card */
static uint32_t block_count  = 0;

const char *img_disk_strerror(img_disk_status_t st) {
    switch (st) {
    case IMG_DISK_OK:              return "ok";
    case IMG_DISK_ERR_NO_CARD:     return "SD card not mounted";
    case IMG_DISK_ERR_OPEN:        return "cannot open the image file";
    case IMG_DISK_ERR_SIZE:        return "image is not a whole number of blocks";
    case IMG_DISK_ERR_FRAGMENTED:  return "image file is fragmented";
    case IMG_DISK_ERR_GEOMETRY:    return "volume geometry is not usable";
    default:                       return "unknown error";
    }
}

img_disk_status_t img_disk_attach(const char *path) {
    img_disk_detach();

    FIL fil;
    FRESULT fr = f_open(&fil, path, FA_READ);
    if (fr != FR_OK) {
        printf("[IMGDISK] f_open(%s) failed: %d\n", path, (int)fr);
        return IMG_DISK_ERR_OPEN;
    }

    FSIZE_t size = f_size(&fil);
    if (size < 512 || (size % 512u) != 0) {
        f_close(&fil);
        return IMG_DISK_ERR_SIZE;
    }

    /* Build the extent list. f_lseek in fast-seek mode fills cltbl and, if the
     * table is too small, reports the size it needed in cltbl[0]. */
    static DWORD cltbl[LINKMAP_ENTRIES];
    cltbl[0] = LINKMAP_ENTRIES;
    fil.cltbl = cltbl;
    fr = f_lseek(&fil, CREATE_LINKMAP);
    if (fr == FR_NOT_ENOUGH_CORE) {
        /* cltbl[0] now holds the entries needed: (extents * 2) + 2. */
        printf("[IMGDISK] image is fragmented (needs %lu link-map entries, "
               "have %d)\n", (unsigned long)cltbl[0], LINKMAP_ENTRIES);
        f_close(&fil);
        return IMG_DISK_ERR_FRAGMENTED;
    }
    if (fr != FR_OK) {
        printf("[IMGDISK] CREATE_LINKMAP failed: %d\n", (int)fr);
        f_close(&fil);
        return IMG_DISK_ERR_OPEN;
    }

    /*
     * cltbl layout, from ff.c's CREATE_LINKMAP branch:
     *
     *   cltbl[0]  items used = 2 + 2 * fragments   (overwrites the size we set)
     *   cltbl[1]  fragment 1 cluster COUNT
     *   cltbl[2]  fragment 1 TOP CLUSTER
     *   cltbl[3]  fragment 2 cluster count ... and so on, 0-terminated
     *
     * So a contiguous file is exactly items == 4. Worth stating explicitly:
     * the count comes first and the cluster second, which is the reverse of
     * the order the field names suggest.
     */
    DWORD items = cltbl[0];
    if (items != 4) {
        printf("[IMGDISK] image occupies %lu fragments; one contiguous run is "
               "required\n", (unsigned long)((items - 2) / 2));
        f_close(&fil);
        return IMG_DISK_ERR_FRAGMENTED;
    }

    FATFS *fs = fil.obj.fs;
    DWORD  sclust = fil.obj.sclust;
    if (!fs || fs->csize == 0 || sclust < 2) {
        f_close(&fil);
        return IMG_DISK_ERR_GEOMETRY;
    }

    /* The sector the file's first cluster lives at, the same arithmetic
     * FatFs's internal clst2sect() performs. */
    first_sector = (uint32_t)(fs->database + (LBA_t)(sclust - 2) * fs->csize);
    block_count  = (uint32_t)(size / 512u);

    /* Cross-check the map against the FIL itself. If these disagree the layout
     * is not what we think it is, and a wrong first_sector would mean writing
     * over some other file on the card. */
    if (cltbl[2] != sclust) {
        printf("[IMGDISK] link map start cluster %lu != file start %lu\n",
               (unsigned long)cltbl[2], (unsigned long)sclust);
        f_close(&fil);
        return IMG_DISK_ERR_GEOMETRY;
    }

    /* The extent's cluster count must actually cover the file, or our flat
     * mapping would run off the end of the allocation and into another file. */
    DWORD extent_clusters = cltbl[1];
    uint32_t extent_blocks = (uint32_t)extent_clusters * fs->csize;
    if (extent_blocks < block_count) {
        printf("[IMGDISK] extent covers %lu blocks but the file is %lu\n",
               (unsigned long)extent_blocks, (unsigned long)block_count);
        f_close(&fil);
        return IMG_DISK_ERR_FRAGMENTED;
    }

    /* Everything needed is now in first_sector/block_count. The FIL is closed:
     * we never touch the image through FatFs on drive 0 again, and leaving it
     * open would only give drive 0's sector cache a chance to hold a stale copy
     * of data we are about to write behind its back. The clusters stay
     * allocated to the file, so nothing else can claim them. */
    f_close(&fil);

    attached = true;
    printf("[IMGDISK] %s mapped to sectors %lu..%lu (%lu blocks, %lu MB)\n",
           path, (unsigned long)first_sector,
           (unsigned long)(first_sector + block_count - 1),
           (unsigned long)block_count,
           (unsigned long)(block_count / 2048u));
    return IMG_DISK_OK;
}

/* Bumped by every write and every attach/detach, so a long reader (a
 * snapshot copy) can tell whether the image changed underneath it. */
static volatile uint32_t generation = 0;

uint32_t img_disk_generation(void) { return generation; }

void img_disk_detach(void) {
    generation++;
    attached = false;
    first_sector = 0;
    block_count = 0;
}

bool     img_disk_attached(void)     { return attached; }
uint32_t img_disk_block_count(void)  { return block_count; }
uint32_t img_disk_first_sector(void) { return first_sector; }

bool img_disk_read(uint32_t block, uint8_t *dst, uint32_t count) {
    if (!attached || block + count > block_count) {
        return false;
    }
    return disk_read(0, dst, (LBA_t)(first_sector + block), count) == RES_OK;
}

bool img_disk_write(uint32_t block, const uint8_t *src, uint32_t count) {
    if (!attached || block + count > block_count) {
        return false;
    }
    generation++;
    return disk_write(0, src, (LBA_t)(first_sector + block), count) == RES_OK;
}
