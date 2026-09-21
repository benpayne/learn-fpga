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

/* How long the bus must be quiet before a swap is considered safe. rosco's
 * inter-command gaps are microseconds to low milliseconds; a quarter second is
 * far beyond anything it does mid-operation while still feeling immediate. */
#define SWAP_IDLE_REQUIRED_MS 250u

static bool     img_open = false;
static FIL      img_file;
static uint32_t img_blocks = 0;

/* Position tracking, so sequential reads avoid a seek. UINT32_MAX means
 * "unknown", forcing a seek on the next access. */
static uint32_t next_block = UINT32_MAX;

/* Single-block cache. */
static uint8_t  cache_buf[512];
static uint32_t cache_block = UINT32_MAX;

/* Deferred swap state. */
static bool     swap_pending = false;
static bool     reload_pending = false;
static uint32_t bus_idle_since_ms = 0;

static sd_image_stats_t stats;

/* Cached root-directory listing of the served image. */
static fatdir_entry_t listing[SD_IMAGE_MAX_ENTRIES];
static int            listing_count = 0;
static bool           listing_truncated = false;
static int            listing_status = 0;
static fatdir_info_t  listing_info;

/* ------------------------------------------------------------------ open */

static void invalidate(void) {
    next_block  = UINT32_MAX;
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

    FRESULT fr = f_open(&img_file, SD_IMAGE_PATH, FA_READ);
    if (fr != FR_OK) {
        printf("[IMG] cannot open %s: %d\n", SD_IMAGE_PATH, (int)fr);
        return false;
    }

    FSIZE_t size = f_size(&img_file);
    if (size < 512) {
        printf("[IMG] %s is too small (%llu bytes)\n",
               SD_IMAGE_PATH, (unsigned long long)size);
        f_close(&img_file);
        return false;
    }
    if (size % 512u != 0) {
        /* Refused rather than truncated: a short final block would be served
         * as garbage and look like filesystem corruption to rosco, which is a
         * miserable thing to debug from the other end of a 5V bus. */
        printf("[IMG] %s is not a whole number of 512-byte blocks (%llu)\n",
               SD_IMAGE_PATH, (unsigned long long)size);
        f_close(&img_file);
        return false;
    }

    img_blocks = (uint32_t)(size / 512u);

    /* A CSD v2 can only express capacity in 512KB units, so sd_emu rounds down
     * to that granularity. Refuse anything under 512KB outright — it would
     * round to a zero-capacity card — and warn about a tail that will be
     * unreachable, rather than letting the served size quietly disagree with
     * the file on disk. */
    if (img_blocks < 1024u) {
        printf("[IMG] %s is under 512KB (%u blocks); the SD capacity format "
               "cannot express it\n", SD_IMAGE_PATH, img_blocks);
        f_close(&img_file);
        img_blocks = 0;
        return false;
    }
    if (img_blocks % 1024u != 0u) {
        printf("[IMG] warning: %s is not a multiple of 512KB; the last %u "
               "blocks will not be served\n",
               SD_IMAGE_PATH, img_blocks % 1024u);
    }

    img_open   = true;
    invalidate();

    printf("[IMG] serving %s: %u blocks (%u KB)\n",
           SD_IMAGE_PATH, img_blocks, img_blocks / 2u);
    return true;
}

void sd_image_refresh_listing(void) {
    listing_count = 0;
    listing_truncated = false;
    listing_status = 0;
    memset(&listing_info, 0, sizeof(listing_info));

    if (!img_open) {
        listing_status = FATDIR_ERR_READ;
        return;
    }

    int n = fatdir_list_root(sd_image_read_block, NULL,
                             listing, SD_IMAGE_MAX_ENTRIES, &listing_info);
    if (n < 0) {
        listing_status = n;
        printf("[IMG] could not read the image's directory: %s\n",
               fatdir_strerror(n));
        return;
    }

    listing_truncated = (n > SD_IMAGE_MAX_ENTRIES);
    listing_count = listing_truncated ? SD_IMAGE_MAX_ENTRIES : n;

    printf("[IMG] image contains %d entr%s (FAT%d)%s\n",
           n, n == 1 ? "y" : "ies", listing_info.fat_bits,
           listing_truncated ? ", listing capped" : "");
}

int sd_image_get_listing(const fatdir_entry_t **entries, bool *truncated) {
    if (entries)   *entries   = listing;
    if (truncated) *truncated = listing_truncated;
    return listing_count;
}

int sd_image_listing_status(void) {
    return listing_status;
}

const fatdir_info_t *sd_image_get_info(void) {
    return &listing_info;
}

void sd_image_close(void) {
    if (img_open) {
        f_close(&img_file);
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

    if (!img_open || block >= img_blocks) {
        return false;
    }

    if (block == cache_block) {
        memcpy(dst, cache_buf, 512);
        stats.cache_hits++;
        stats.blocks_served++;
        return true;
    }

    if (block != next_block) {
        FRESULT fr = f_lseek(&img_file, (FSIZE_t)block * 512u);
        if (fr != FR_OK) {
            stats.read_errors++;
            invalidate();
            return false;
        }
        stats.seeks++;
    }

    UINT br = 0;
    FRESULT fr = f_read(&img_file, cache_buf, 512, &br);
    if (fr != FR_OK || br != 512) {
        stats.read_errors++;
        invalidate();
        return false;
    }

    cache_block = block;
    next_block  = block + 1u;
    memcpy(dst, cache_buf, 512);
    stats.blocks_served++;
    return true;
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

void sd_image_request_reload(void) {
    reload_pending = true;
    bus_idle_since_ms = to_ms_since_boot(get_absolute_time());
    printf("[IMG] reload requested, waiting for an idle bus\n");
}

bool sd_image_service(bool bus_busy) {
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
