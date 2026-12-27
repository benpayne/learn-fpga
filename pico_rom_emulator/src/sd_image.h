/*
 * sd_image.h — disk image backing store for the rosco SD card emulator.
 *
 * Serves 512-byte blocks out of a flat image file on the Pico's own SD card,
 * and handles replacing that image from the web UI without tearing a read that
 * rosco has in flight.
 *
 * Plugs into sd_emu as its sd_emu_read_block_fn.
 */

#ifndef SD_IMAGE_H
#define SD_IMAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "fatdir.h"

/* Where the served image lives, and where an upload is staged before it is
 * promoted. Both on the Pico's SD card. */
#define SD_IMAGE_PATH      "/rosco/disk.img"
#define SD_IMAGE_NEW_PATH  "/rosco/disk.new"
#define SD_IMAGE_OLD_PATH  "/rosco/disk.old"

/*
 * Open the image and make it available to the emulator.
 * Returns false if the SD card is not mounted or the image is missing,
 * unreadable, or not a whole number of 512-byte blocks.
 */
bool sd_image_open(void);

void sd_image_close(void);

/* Size of the currently served image, in 512-byte blocks. 0 if not open. */
uint32_t sd_image_num_blocks(void);

/* sd_emu_read_block_fn. ctx is unused. */
bool sd_image_read_block(uint32_t block, uint8_t *dst, void *ctx);

/* Write one 512-byte block of the served image (rosco's CMD24). Core1 only.
 * Fails while core0 holds the lease. Afterwards the root listing is rebuilt
 * once the bus has been quiet, and core0's FatFs view of the image is
 * remounted before its next use, since rosco may have changed the FAT. */
bool sd_image_write_block(uint32_t block, const uint8_t *src, void *ctx);

/*
 * Ask for the staged image at SD_IMAGE_NEW_PATH to replace the live one.
 *
 * The swap does NOT happen here — it happens in sd_image_service() once the
 * bus has been quiet long enough that no read can be in flight. Returns false
 * if no staged image is present.
 */
bool sd_image_request_swap(void);

bool sd_image_swap_pending(void);

/*
 * Ask for the image to be closed and reopened (and its listing rebuilt).
 * Like a swap, this happens in sd_image_service() once the bus is idle, never
 * underneath a read in flight. Use after changing the image on the card.
 */
void sd_image_request_reload(void);

/*
 * Borrow the SD card from core1.
 *
 * Core1 owns the card; core0 must lease it before any FatFs call. The lease is
 * granted only once rosco's chip select has gone idle. While it is held, block
 * reads fail rather than returning stale data, so a rosco read in that window
 * errors instead of being served 0xFF as if it were real data.
 *
 * Returns false if the lease was not granted within timeout_ms.
 */
bool sd_image_lease_acquire(uint32_t timeout_ms);
void sd_image_lease_release(void);
bool sd_image_lease_held(void);

/*
 * Perform a requested swap if the bus is idle. Call from the same loop that
 * calls sd_slave_poll(); bus_busy is that loop's view of chip select.
 *
 * Returns true on the call where a swap actually completed.
 */
bool sd_image_service(bool bus_busy);

/*
 * The root directory of the served image — what rosco will see.
 *
 * Built on core1 right after the image is opened (and again after a swap),
 * never on demand. Parsing it means reading the image through FatFs, and only
 * core1 may do that; a web request arriving on core0 must be served from this
 * cache rather than going to the card itself.
 */
#define SD_IMAGE_MAX_ENTRIES 96

void sd_image_refresh_listing(void);

/*
 * Ask core1 to rebuild the listing. Use this from core0 after changing the
 * image: calling sd_image_refresh_listing() directly would parse the image on
 * the wrong core, and while the card lease is held every block read fails by
 * design, so it would cache an empty directory.
 */
void sd_image_request_listing_refresh(void);

/* Returns the entry count; *entries points at the cached array.
 * *truncated is set if the directory held more than SD_IMAGE_MAX_ENTRIES. */
int  sd_image_get_listing(const fatdir_entry_t **entries, bool *truncated);

/* Negative fatdir_status_t if the last parse failed, 0 otherwise. */
int  sd_image_listing_status(void);

/*
 * True when no rebuild is pending or in progress. A rebuild reads the card and
 * takes milliseconds, so a reader that does not wait can catch the listing
 * half-built — which is what made the UI report an empty image immediately
 * after an upload.
 */
bool sd_image_listing_ready(void);
bool sd_image_listing_wait(uint32_t timeout_ms);

/* Volume geometry from the last successful parse. */
const fatdir_info_t *sd_image_get_info(void);

/* Diagnostics. */
typedef struct {
    uint32_t blocks_served;
    uint32_t cache_hits;
    uint32_t seeks;
    uint32_t read_errors;
    uint32_t swaps;
    uint32_t blocks_written;
    uint32_t write_errors;
} sd_image_stats_t;

void sd_image_get_stats(sd_image_stats_t *out);

#endif /* SD_IMAGE_H */
