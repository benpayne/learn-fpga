/*
 * Host test of snapshot.c with the real FatFs and img_disk.c.
 *
 * The "Pico's card" is a file (argv[1]) holding a FAT volume with
 * /rosco/disk.img on it. The test saves a snapshot of the image, then
 * restores it to /rosco/disk.new, driving snapshot_poll() like core0 does.
 * run.sh then checks the copies with fsck and mtools.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "diskio.h"
#include "img_disk.h"
#include "sd_image.h"
#include "snapshot.h"

/* ----------------------------------------------------------- the card */

static FILE *card;

DSTATUS disk_status(BYTE pdrv)     { return pdrv == 0 && card ? 0 : STA_NOINIT; }
DSTATUS disk_initialize(BYTE pdrv) { return disk_status(pdrv); }

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv != 0) return RES_PARERR;
    if (fseek(card, (long)sector * 512L, SEEK_SET) != 0) return RES_ERROR;
    return fread(buff, 512, count, card) == count ? RES_OK : RES_ERROR;
}

static unsigned writes_left = 0;    /* >0: fail the write after this many */

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv != 0) return RES_PARERR;
    if (writes_left && --writes_left == 0) return RES_ERROR;  /* one glitch */
    if (fseek(card, (long)sector * 512L, SEEK_SET) != 0) return RES_ERROR;
    return fwrite(buff, 512, count, card) == count ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    (void)buff;
    if (pdrv != 0) return RES_PARERR;
    if (cmd == CTRL_SYNC) { fflush(card); return RES_OK; }
    return RES_PARERR;
}

DWORD get_fattime(void) { return ((DWORD)(2026 - 1980) << 25) | (1u << 21) | (1u << 16); }

/* ------------------------------------------------- sd_image stand-ins */

static int swaps_requested = 0;
bool sd_image_lease_acquire(uint32_t timeout_ms) { (void)timeout_ms; return true; }
void sd_image_lease_release(void) { }
bool sd_image_swap_pending(void) { return false; }
bool sd_image_request_swap(void) { swaps_requested++; return true; }

/* ----------------------------------------------------------- harness */

static int failures = 0;
static void check(int cond, const char *what) {
    printf("  %s  %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond) failures++;
}

static char status[2048];

static int run_job(void) {
    for (int i = 0; i < 1000000; i++) {
        snapshot_status_json(status, sizeof(status));
        if (strncmp(status, "{\"job\":null", 11) == 0) return 1;
        snapshot_poll();
    }
    return 0;
}

int main(int argc, char **argv) {
    static FATFS fs;
    char err[96] = "";

    if (argc < 2 || !(card = fopen(argv[1], "r+b"))) {
        fprintf(stderr, "usage: snapshot_test card.bin\n");
        return 2;
    }
    check(f_mount(&fs, "0:", 1) == FR_OK, "card mounts");
    check(img_disk_attach(SD_IMAGE_PATH) == IMG_DISK_OK, "image attaches");

    printf("save\n");
    check(!snapshot_start_save("bad/name", err, sizeof(err)), "bad name refused");
    check(snapshot_start_save("t1", err, sizeof(err)), "save starts");
    check(!snapshot_start_save("t2", err, sizeof(err)), "a second job is refused");
    check(run_job(), "save finishes");
    printf("    %s\n", status);
    check(strstr(status, "\"ok\":true") != NULL, "save succeeded");
    check(strstr(status, "{\"name\":\"t1\"") != NULL, "t1 is listed");

    printf("save with a write glitch\n");
    writes_left = 5;                     /* the 5th write fails once */
    check(snapshot_start_save("t2", err, sizeof(err)), "save starts");
    check(run_job(), "save finishes");
    check(strstr(status, "\"ok\":true") != NULL, "it succeeded despite the glitch");

    printf("restore\n");
    check(!snapshot_start_restore("nope", err, sizeof(err)), "missing snapshot refused");
    check(snapshot_start_restore("t1", err, sizeof(err)), "restore starts");
    if (err[0]) printf("    (%s)\n", err);
    check(run_job(), "restore finishes");
    printf("    %s\n", status);
    check(strstr(status, "\"ok\":true") != NULL, "restore succeeded");
    check(swaps_requested == 1, "an image swap was requested");

    printf("delete\n");
    check(snapshot_delete("t2", err, sizeof(err)), "t2 deleted");
    snapshot_status_json(status, sizeof(status));
    const char *list = strstr(status, "\"snapshots\"");
    check(list && strstr(list, "\"t2\"") == NULL && strstr(list, "\"t1\"") != NULL,
          "listing shows t1 only");

    img_disk_detach();
    f_unmount("0:");
    fclose(card);
    printf("\n%s\n", failures ? "FAILED" : "all ok");
    return failures != 0;
}
