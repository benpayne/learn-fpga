/*
 * sd_image.c — disk image backing store for the rosco SD card emulator.
 *
 * Three things are going on here.
 *
 * 1. A persistent file handle. sd_storage.c's sd_read_file() opens and closes
 *    the file on every call, which is fine for firmware blobs but wasteful at
 *    one block per call. We keep the FIL open and only f_lseek when the
 *    requested block is not the one that naturally follows the last — which,
 *    for the sequential runs a filesystem actually produces, is almost never.
 *
 * 2. A one-block cache. FAT re-reads the same directory and table sectors
 *    constantly, and rosco has no cache of its own worth the name.
 *
 * 3. A deferred atomic swap, so a WiFi upload cannot change the image out from
 *    under a read that is in progress.
 *
 * On that last point, an honest limitation, also recorded as R7 in
 * specs/006-rosco-sd-emulator/research.md: waiting for bus idle guarantees no
 * *torn read*. It does not give rosco a coherent filesystem. rosco caches FAT
 * structures, and this interface has no card-detect line with which to
 * announce a change, so a swap between two reads still leaves rosco holding
 * stale metadata. The swap is safe at the block layer and the user must still
 * reset rosco (or remount) for a new image to be meaningfully visible. Pretending
 * otherwise would be worse than the limitation.
 */

#include "sd_image.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "ff.h"
#include "sd_storage.h"
#include "img_disk.h"

/* How long the bus must be quiet before a swap is considered safe. rosco's
 * inter-command gaps are microseconds to low milliseconds; a quarter second is
 * far beyond anything it does mid-operation while still feeling immediate. */
#define SWAP_IDLE_REQUIRED_MS 250u

static bool     img_open = false;
static FATFS    img_fs;               /* the image mounted as FatFs drive 1 */
static uint32_t img_blocks = 0;

/*
 * Card lease.
 *
 * Core1 owns the SD card. When core0 needs it — to write an uploaded file into
 * the image — it asks, and core1 hands over once rosco's chip select has been
 * idle, then touches nothing until core0 gives it back.
 *
 * While core0 holds the lease, block reads fail, so a rosco read landing in
 * that window errors out. That is the deliberate trade: the alternative is
 * core1 stalling mid-payload, which would feed rosco 0xFF as data with no
 * indication anything was wrong. An honest failure beats silent corruption,
 * and uploads happen while rosco is idle anyway.
 */
static volatile bool lease_requested = false;
static volatile bool lease_granted   = false;

/* Single-block cache. */
static uint8_t  cache_buf[512];
static uint32_t cache_block = UINT32_MAX;

/* Deferred swap state. */
static bool     swap_pending = false;
static bool     reload_pending = false;
static volatile bool listing_refresh_pending = false;
static volatile bool listing_building = false;
static uint32_t bus_idle_since_ms = 0;

/* rosco has written to the image: rebuild the listing once the bus is quiet
 * (core1), and remount core0's FatFs volume before it next uses it. */
static volatile bool host_wrote = false;
static volatile bool img_fs_stale = false;
static uint32_t host_quiet_since_ms = 0;

static sd_image_stats_t stats;

/* Cached root-directory listing of the served image. */
static fatdir_entry_t listing[SD_IMAGE_MAX_ENTRIES];
static int            listing_count = 0;
static bool           listing_truncated = false;
static int            listing_status = 0;
static fatdir_info_t  listing_info;

/* ------------------------------------------------------------------ open */

static void invalidate(void) {
    cache_block = UINT32_MAX;
}

bool sd_image_open(void) {
    if (img_open) {
        return true;
    }
    if (!sd_is_present()) {
        printf("[IMG] SD card not mounted\n");
        return false;
    }

    /* Resolve the image to absolute sectors so it can be a FatFs volume of its
     * own without FatFs ever being re-entered. See img_disk.h. */
    img_disk_status_t st = img_disk_attach(SD_IMAGE_PATH);
    if (st != IMG_DISK_OK) {
        printf("[IMG] cannot use %s: %s\n",
               SD_IMAGE_PATH, img_disk_strerror(st));
        if (st == IMG_DISK_ERR_FRAGMENTED) {
            printf("[IMG] copy the image off the card and back on to make it "
                   "contiguous.\n");
        }
        return false;
    }

    img_blocks = img_disk_block_count();

    if (img_blocks < 1024u) {
        printf("[IMG] %s is under 512KB (%lu blocks); the SD capacity format "
               "cannot express it\n", SD_IMAGE_PATH, (unsigned long)img_blocks);
        img_disk_detach();
        img_blocks = 0;
        return false;
    }
    if (img_blocks % 1024u != 0u) {
        printf("[IMG] warning: %s is not a multiple of 512KB; the last %lu "
               "blocks will not be served\n",
               SD_IMAGE_PATH, (unsigned long)(img_blocks % 1024u));
    }

    /* Mount the image itself. Failure is not fatal: rosco can still be served
     * raw blocks, we just cannot list or modify the contents. */
    FRESULT fr = f_mount(&img_fs, IMG_DISK_PATH, 1);
    if (fr != FR_OK) {
        printf("[IMG] image mounted for serving but its filesystem did not "
               "mount (%d); contents cannot be listed or changed\n", (int)fr);
    }

    img_open = true;
    invalidate();

    printf("[IMG] serving %s: %lu blocks (%lu KB)\n",
           SD_IMAGE_PATH, (unsigned long)img_blocks,
           (unsigned long)(img_blocks / 2u));
    return true;
}

void sd_image_refresh_listing(void) {
    /*
     * listing_count is NOT cleared up front. Parsing reads the card and takes
     * milliseconds, and core0 serves /image/files straight out of this cache —
     * zeroing first meant a request arriving mid-rebuild saw an empty
     * directory and the UI reported the image as empty right after an upload.
     *
     * The count is published only once the new listing is complete, and
     * listing_building lets a reader wait for the rebuild instead of catching
     * it halfway.
     */
    listing_building = true;
    listing_truncated = false;
    listing_status = 0;
    memset(&listing_info, 0, sizeof(listing_info));

    if (!img_open) {
        listing_status = FATDIR_ERR_READ;
        listing_count = 0;
        listing_building = false;
        return;
    }

    int n = fatdir_list_root(sd_image_read_block, NULL,
                             listing, SD_IMAGE_MAX_ENTRIES, &listing_info);
    if (n < 0) {
        listing_status = n;
        listing_count = 0;
        listing_building = false;
        printf("[IMG] could not read the image's directory: %s\n",
               fatdir_strerror(n));
        return;
    }

    listing_truncated = (n > SD_IMAGE_MAX_ENTRIES);
    listing_count = listing_truncated ? SD_IMAGE_MAX_ENTRIES : n;
    listing_building = false;

    printf("[IMG] image contains %d entr%s (FAT%d)%s\n",
           n, n == 1 ? "y" : "ies", listing_info.fat_bits,
           listing_truncated ? ", listing capped" : "");
}

int sd_image_get_listing(const fatdir_entry_t **entries, bool *truncated) {
    if (entries)   *entries   = listing;
    if (truncated) *truncated = listing_truncated;
    return listing_count;
}

bool sd_image_listing_ready(void) {
    return !listing_refresh_pending && !listing_building;
}

bool sd_image_listing_wait(uint32_t timeout_ms) {
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    while (!sd_image_listing_ready()) {
        if (time_reached(deadline)) {
            return false;
        }
        tight_loop_contents();
    }
    return true;
}

int sd_image_listing_status(void) {
    return listing_status;
}

const fatdir_info_t *sd_image_get_info(void) {
    return &listing_info;
}

void sd_image_close(void) {
    if (img_open) {
        f_unmount(IMG_DISK_PATH);
        img_disk_detach();
        img_open   = false;
        img_blocks = 0;
        invalidate();
    }
}

uint32_t sd_image_num_blocks(void) {
    return img_open ? img_blocks : 0;
}

/* ------------------------------------------------------------------ read */

bool sd_image_read_block(uint32_t block, uint8_t *dst, void *ctx) {
    (void)ctx;

    if (!img_open || block >= img_blocks || lease_granted) {
        return false;
    }

    if (block == cache_block) {
        memcpy(dst, cache_buf, 512);
        stats.cache_hits++;
        stats.blocks_served++;
        return true;
    }

    /* Straight to the SD driver. No f_read, no seek: img_disk turned the
     * image into a flat run of sectors at attach time. */
    if (!img_disk_read(block, cache_buf, 1)) {
        stats.read_errors++;
        invalidate();
        return false;
    }

    cache_block = block;
    memcpy(dst, cache_buf, 512);
    stats.blocks_served++;
    return true;
}

bool sd_image_write_block(uint32_t block, const uint8_t *src, void *ctx) {
    (void)ctx;

    if (!img_open || block >= img_blocks || lease_granted) {
        stats.write_errors++;
        return false;
    }
    if (!img_disk_write(block, src, 1)) {
        stats.write_errors++;
        invalidate();
        return false;
    }
    if (block == cache_block) {
        memcpy(cache_buf, src, 512);
    }
    stats.blocks_written++;
    host_quiet_since_ms = to_ms_since_boot(get_absolute_time());
    img_fs_stale = true;
    host_wrote = true;
    return true;
}

/* ----------------------------------------------------------- card lease */

bool sd_image_lease_acquire(uint32_t timeout_ms) {
    lease_requested = true;
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    while (!lease_granted) {
        if (time_reached(deadline)) {
            lease_requested = false;
            /* core1 may have granted it between the test above and the line
             * before: then it is ours, and must be released, not dropped. */
            if (lease_granted) {
                break;
            }
            return false;
        }
        tight_loop_contents();
    }
    /* rosco may have changed the image's FAT and directories since core0's
     * FatFs last looked: its cached window and free-cluster hints are stale. */
    if (img_fs_stale && img_open) {
        img_fs_stale = false;
        f_mount(&img_fs, IMG_DISK_PATH, 1);
    }
    return true;
}

void sd_image_lease_release(void) {
    lease_requested = false;
    lease_granted   = false;
    invalidate();     /* core0 may have changed the image underneath us */
}

bool sd_image_lease_held(void) {
    return lease_granted;
}

/* ------------------------------------------------------------------ swap */

bool sd_image_request_swap(void) {
    if (!sd_is_present() || !sd_file_exists(SD_IMAGE_NEW_PATH)) {
        return false;
    }
    swap_pending = true;
    /* Reset the idle timer so a swap requested mid-transaction waits out a
     * full quiet period rather than firing on a stale timestamp. */
    bus_idle_since_ms = to_ms_since_boot(get_absolute_time());
    printf("[IMG] swap requested, waiting for an idle bus\n");
    return true;
}

bool sd_image_swap_pending(void) {
    return swap_pending;
}

void sd_image_request_listing_refresh(void) {
    listing_refresh_pending = true;
}

void sd_image_request_reload(void) {
    reload_pending = true;
    bus_idle_since_ms = to_ms_since_boot(get_absolute_time());
    printf("[IMG] reload requested, waiting for an idle bus\n");
}

bool sd_image_service(bool bus_busy) {
    /* Hand the card to core0 if it asked and rosco is quiet. Checked before
     * the swap/reload work so an upload is not queued behind them. */
    if (lease_requested && !lease_granted) {
        if (!bus_busy) {
            lease_granted = true;
        }
        return false;
    }
    if (lease_granted) {
        return false;        /* core0 has the card; touch nothing */
    }

    /* After rosco writes, re-list once it has been quiet for a while, so a
     * burst of block writes costs one rebuild. */
    if (host_wrote) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if (bus_busy) {
            host_quiet_since_ms = now;
        } else if ((now - host_quiet_since_ms) >= SWAP_IDLE_REQUIRED_MS) {
            host_wrote = false;
            sd_image_refresh_listing();
            return true;
        }
    }

    /* Cheapest pending job first: re-reading the directory needs no remount. */
    if (listing_refresh_pending) {
        listing_refresh_pending = false;
        sd_image_refresh_listing();
        return true;
    }

    if (!swap_pending && !reload_pending) {
        return false;
    }

    uint32_t now = to_ms_since_boot(get_absolute_time());

    if (bus_busy) {
        bus_idle_since_ms = now;
        return false;
    }
    if ((now - bus_idle_since_ms) < SWAP_IDLE_REQUIRED_MS) {
        return false;
    }

    /* A plain reload: reopen whatever is on the card now and re-read its
     * directory. No renaming, so it cannot lose the current image. */
    if (reload_pending && !swap_pending) {
        reload_pending = false;
        sd_image_close();
        if (sd_image_open()) {
            sd_image_refresh_listing();
            printf("[IMG] image reloaded\n");
            return true;
        }
        printf("[IMG] reload failed; no image is being served\n");
        return false;
    }
    reload_pending = false;

    /* Bus has been quiet long enough: nothing can be mid-read. */
    sd_image_close();

    /* Keep the outgoing image rather than deleting it. If the new one turns
     * out to be unopenable we fall back to it below, and even when the swap
     * succeeds it is the only copy of what was working a moment ago. */
    sd_delete_file(SD_IMAGE_OLD_PATH);
    if (sd_file_exists(SD_IMAGE_PATH)) {
        sd_rename_file(SD_IMAGE_PATH, SD_IMAGE_OLD_PATH);
    }

    if (!sd_rename_file(SD_IMAGE_NEW_PATH, SD_IMAGE_PATH)) {
        printf("[IMG] swap failed to rename; restoring previous image\n");
        sd_rename_file(SD_IMAGE_OLD_PATH, SD_IMAGE_PATH);
        swap_pending = false;
        sd_image_open();
        return false;
    }

    swap_pending = false;

    if (!sd_image_open()) {
        printf("[IMG] new image is unusable; restoring previous\n");
        sd_rename_file(SD_IMAGE_PATH, SD_IMAGE_NEW_PATH);
        sd_rename_file(SD_IMAGE_OLD_PATH, SD_IMAGE_PATH);
        sd_image_open();
        return false;
    }

    stats.swaps++;
    sd_image_refresh_listing();
    printf("[IMG] image swapped. rosco must be reset for it to see the "
           "new filesystem.\n");
    return true;
}

void sd_image_get_stats(sd_image_stats_t *out) {
    *out = stats;
}
