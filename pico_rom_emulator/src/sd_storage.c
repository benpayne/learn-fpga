/*
 * sd_storage.c - SD card storage driver for Pico W ROM emulator
 *
 * Implemented on top of the no-OS-FatFS-SD-SPI-RPi-Pico library
 * (Carl Kugler, Apache-2.0):
 *   https://github.com/carlk3/no-OS-FatFS-SD-SPI-RPi-Pico
 *
 * Hardware mapping (see src/hw_config.c):
 *   SPI1  SCK=GP10  MOSI=GP11  MISO=GP12  CS=GP13
 *
 * FatFs "logical drive" is "0:" (see hw_config.c sd_cards[].pcName).
 * We mount the drive once in sd_init() and keep it mounted for the life
 * of the program.
 */

#include "sd_storage.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "ff.h"
#include "diskio.h"
#include "sd_card.h"
#include "hw_config.h"

/* --- state -------------------------------------------------------------- */

static bool sd_initialized = false;
static FIL  write_fil;              /* currently open file for sd_write_file_* */
static bool write_open = false;

/* --- init / status ------------------------------------------------------ */

/* Raw SPI init sequence: mimics the working FemtoRV spi_sd.c driver exactly
 * but using Pico hardware SPI. Runs the FULL init (CMD0, CMD8, CMD55+ACMD41,
 * CMD58) so we can see which command actually fails. If the same card works
 * on the FemtoRV bit-bang driver but fails here, this test will pinpoint
 * whether the issue is SPI timing or something about how the no-OS-FatFS
 * library specifically structures the command flow.
 */
#include "hardware/spi.h"
#include "hardware/gpio.h"

static uint8_t raw_xfer(uint8_t tx) {
    uint8_t rx = 0xFF;
    spi_write_read_blocking(spi1, &tx, &rx, 1);
    return rx;
}

static uint8_t raw_send_cmd(uint8_t cmd, uint32_t arg, uint8_t crc) {
    /* Send 1 dummy byte, then 6-byte command packet */
    raw_xfer(0xFF);
    raw_xfer(0x40 | (cmd & 0x3F));
    raw_xfer((arg >> 24) & 0xFF);
    raw_xfer((arg >> 16) & 0xFF);
    raw_xfer((arg >>  8) & 0xFF);
    raw_xfer((arg >>  0) & 0xFF);
    raw_xfer(crc);

    /* Poll up to 500 bytes for response (MISO != 0xFF) */
    uint8_t r = 0xFF;
    for (int i = 0; i < 500; i++) {
        r = raw_xfer(0xFF);
        if (r != 0xFF) return r;
    }
    return 0xFF;
}

static void sd_raw_probe(void) {
    const uint PIN_SCK = 10, PIN_MOSI = 11, PIN_MISO = 12, PIN_CS = 13;

    printf("[SD] raw SPI probe starting...\n");

    /* Configure SPI1 at 400 kHz (SD spec init rate) */
    spi_init(spi1, 400 * 1000);
    spi_set_format(spi1, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_set_function(PIN_SCK,  GPIO_FUNC_SPI);
    gpio_set_function(PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MISO, GPIO_FUNC_SPI);
    gpio_init(PIN_CS);
    gpio_set_dir(PIN_CS, GPIO_OUT);
    gpio_put(PIN_CS, 1);  /* deselect */

    /* SD power-up: CS high, MOSI high, at least 74 clocks with 0xFF */
    sleep_ms(2);
    uint8_t rx_idle[10];
    for (int i = 0; i < 10; i++) {
        uint8_t tx = 0xFF;
        spi_write_read_blocking(spi1, &tx, &rx_idle[i], 1);
    }
    printf("[SD] idle MISO bytes (CS high, 10 dummy 0xFF sent):");
    for (int i = 0; i < 10; i++) printf(" %02X", rx_idle[i]);
    printf("\n");

    /* Send CMD0 (GO_IDLE_STATE) with CS low. Expect response 0x01. */
    gpio_put(PIN_CS, 0);
    /* 1 dummy byte before command */
    uint8_t dummy = 0xFF, rx = 0;
    spi_write_read_blocking(spi1, &dummy, &rx, 1);
    /* CMD0 = 0x40 | 0, arg=0, CRC=0x95 */
    uint8_t cmd0[] = {0x40, 0x00, 0x00, 0x00, 0x00, 0x95};
    uint8_t cmd0_rx[6];
    spi_write_read_blocking(spi1, cmd0, cmd0_rx, 6);
    /* Poll up to 16 bytes for non-0xFF response */
    uint8_t resp = 0xFF;
    int poll_idx = -1;
    for (int i = 0; i < 16; i++) {
        uint8_t t = 0xFF, r = 0xFF;
        spi_write_read_blocking(spi1, &t, &r, 1);
        if (r != 0xFF) { resp = r; poll_idx = i; break; }
    }
    gpio_put(PIN_CS, 1);
    /* 1 more clock after CS high */
    spi_write_read_blocking(spi1, &dummy, &rx, 1);

    if (poll_idx < 0) {
        printf("[SD] CMD0 response: NONE (MISO stayed 0xFF)\n");
        printf("[SD]   -> card not responding. Check wiring/power/card.\n");
        goto probe_done;
    } else if (resp == 0x01) {
        printf("[SD] CMD0 response: 0x01 (idle) after %d byte(s) - OK!\n",
               poll_idx);
    } else {
        printf("[SD] CMD0 response: 0x%02X (unexpected) after %d byte(s)\n",
               resp, poll_idx);
        goto probe_done;
    }

    /* Now continue with a full FemtoRV-style init sequence using raw SPI */
    uint8_t r;

    /* Two filler bytes after CMD0 (matches FemtoRV) */
    raw_xfer(0xFF);
    raw_xfer(0xFF);

    /* CMD8: check voltage range, echo 0xAA check pattern */
    r = raw_send_cmd(8, 0x000001AA, 0x87);
    printf("[SD-RAW] CMD8 response: 0x%02X\n", r);
    if (r == 0x01) {
        /* Read R7: 4 more bytes. Expect last byte to echo 0xAA */
        uint8_t r7[4];
        for (int i = 0; i < 4; i++) r7[i] = raw_xfer(0xFF);
        printf("[SD-RAW] CMD8 R7: %02X %02X %02X %02X\n",
               r7[0], r7[1], r7[2], r7[3]);
    }

    /* Now the critical part: CMD55 + ACMD41 with 100ms delay, matching
     * FemtoRV exactly. Loop until ACMD41 returns 0x00. */
    for (int attempt = 0; attempt < 10; attempt++) {
        uint8_t r55 = raw_send_cmd(55, 0x00000000, 0x95);
        printf("[SD-RAW] attempt %d: CMD55 response: 0x%02X\n", attempt, r55);
        sleep_ms(100);  /* FemtoRV waits 100ms before ACMD41 */
        uint8_t r41 = raw_send_cmd(41, 0x40000000, 0x95);
        printf("[SD-RAW] attempt %d: ACMD41 response: 0x%02X\n", attempt, r41);
        if (r41 == 0x00) {
            printf("[SD-RAW] ACMD41 completed - card ready!\n");
            break;
        }
        if (r41 != 0x01 && r41 != 0xFF) {
            printf("[SD-RAW] Unexpected ACMD41 response, aborting\n");
            break;
        }
    }

probe_done:
    /* Deselect + extra clocks so library can take over cleanly */
    gpio_put(PIN_CS, 1);
    for (int i = 0; i < 10; i++) raw_xfer(0xFF);

    /* Deinit SPI1 so the library reinitializes it fresh */
    spi_deinit(spi1);
    gpio_set_function(PIN_SCK,  GPIO_FUNC_SIO);
    gpio_set_function(PIN_MOSI, GPIO_FUNC_SIO);
    gpio_set_function(PIN_MISO, GPIO_FUNC_SIO);
    sleep_ms(5);

    printf("[SD] raw probe done.\n");
}

static const char *fresult_str(FRESULT fr) {
    switch (fr) {
    case FR_OK:             return "ok";
    case FR_DISK_ERR:       return "low-level I/O error - card not responding";
    case FR_NOT_READY:      return "drive not ready - card init failed";
    case FR_NO_FILESYSTEM:  return "no FAT filesystem found";
    case FR_INVALID_DRIVE:  return "invalid drive";
    case FR_WRITE_PROTECTED:return "write protected";
    default:                return "see ff.h FRESULT";
    }
}

/* Printed after a failed probe. The failure modes below are the ones that
 * actually happen during bring-up, in rough order of likelihood. */
static void sd_diagnose_hint(void) {
    printf("\n[SD] --- bring-up checklist ---\n");
    printf("[SD] Wiring is NOT free choice: on SPI1 the RP2040 fixes the\n");
    printf("[SD]   pin functions. GP10 can only be SCK, GP12 can only be\n");
    printf("[SD]   MISO. Swapping those two is the classic mistake and\n");
    printf("[SD]   looks exactly like an absent card.\n");
    printf("[SD]     SCK=GP10  MOSI=GP11  MISO=GP12  CS=GP13\n");
    printf("[SD] Power: a module with an AMS1117 regulator and a 74LVC125\n");
    printf("[SD]   needs 5V in (Pico VBUS, pin 40). On 3.3V the regulator\n");
    printf("[SD]   drops to ~2.2V, below the card's 2.7V minimum, and the\n");
    printf("[SD]   card stays silent. A bare breakout with no regulator\n");
    printf("[SD]   wants 3.3V and 5V will destroy it.\n");
    printf("[SD] Read the probe output above:\n");
    printf("[SD]   idle bytes all 0xFF + CMD0 NONE -> card unpowered, not\n");
    printf("[SD]     clocked, or MISO not connected back to GP12\n");
    printf("[SD]   idle bytes all 0x00             -> MISO stuck low; check\n");
    printf("[SD]     for a wiring swap or a driver fighting the line\n");
    printf("[SD]   CMD0 0x01 then ACMD41 never 0x00 -> card is alive and the\n");
    printf("[SD]     wiring is good; an init/voltage issue, not wiring\n");
    printf("[SD]   all commands fine but mount fails -> wiring is fine, the\n");
    printf("[SD]     filesystem is not FAT16/FAT32/exFAT\n");
    printf("[SD] ------------------------------\n\n");
}

bool sd_init(void) {
    if (sd_initialized) return true;

    sd_card_t *pSD = sd_get_by_num(0);
    if (!pSD) {
        printf("[SD] sd_get_by_num(0) returned NULL\n");
        return false;
    }

    /* Mount the filesystem (opt=1 → mount immediately, fail fast) */
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("[SD] f_mount failed: %d (%s)\n", (int)fr, fresult_str(fr));

        /* The mount failed, so nothing is going to be disturbed by probing.
         * The raw probe walks CMD0/CMD8/ACMD41 by hand and reports which one
         * fails, which separates "no card is responding at all" (wiring or
         * power) from "the card talks but the filesystem is wrong". It
         * restores the pins afterwards, so a later retry is unaffected. */
        sd_raw_probe();
        sd_diagnose_hint();

        sd_initialized = false;
        return false;
    }

    printf("[SD] Mounted FAT32 on %s (SPI1 GP10/11/12, CS=GP13)\n",
           pSD->pcName);
    sd_initialized = true;
    return true;
}

bool sd_is_present(void) {
    return sd_initialized;
}

/* --- file read ---------------------------------------------------------- */

int32_t sd_read_file(const char *path, uint8_t *buf, uint32_t offset, uint32_t len) {
    if (!sd_initialized || !path || !buf) return -1;

    FIL f;
    FRESULT fr = f_open(&f, path, FA_READ);
    if (fr != FR_OK) return -1;

    if (offset > 0) {
        fr = f_lseek(&f, (FSIZE_t)offset);
        if (fr != FR_OK) {
            f_close(&f);
            return -1;
        }
    }

    UINT br = 0;
    fr = f_read(&f, buf, (UINT)len, &br);
    f_close(&f);
    return (fr == FR_OK) ? (int32_t)br : -1;
}

int32_t sd_file_size(const char *path) {
    if (!sd_initialized || !path) return -1;
    FILINFO fno;
    FRESULT fr = f_stat(path, &fno);
    return (fr == FR_OK) ? (int32_t)fno.fsize : -1;
}

bool sd_file_exists(const char *path) {
    if (!sd_initialized || !path) return false;
    FILINFO fno;
    return (f_stat(path, &fno) == FR_OK);
}

/* --- WiFi config parsing ----------------------------------------------- */

/* Parse key=value lines from /wifi.cfg. Recognised keys:
 *   ssid, password, hostname
 * Unknown keys are ignored. On any failure we keep the caller-supplied
 * defaults (caller is expected to preload "CHANGEME"/"pico-rom").
 *
 * We still overwrite with defaults when the file/key is missing so a
 * fresh caller doesn't have to preload anything.
 */
bool sd_read_wifi_config(char *ssid, char *password, char *hostname) {
    /* Always start with defaults, then overlay any values we find. */
    strncpy(ssid,     "CHANGEME",  64); ssid[63]     = '\0';
    strncpy(password, "CHANGEME",  64); password[63] = '\0';
    strncpy(hostname, "pico-rom",  64); hostname[63] = '\0';

    if (!sd_initialized) return false;

    FIL f;
    if (f_open(&f, "/wifi.cfg", FA_READ) != FR_OK) return false;

    char line[192];
    while (f_gets(line, sizeof(line), &f) != NULL) {
        /* Strip CR/LF */
        size_t n = strlen(line);
        while (n > 0 && (line[n-1] == '\n' || line[n-1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0 || line[0] == '#') continue;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;

        /* Trim leading spaces on key/val */
        while (*key == ' ' || *key == '\t') key++;
        while (*val == ' ' || *val == '\t') val++;

        if (strcmp(key, "ssid") == 0) {
            strncpy(ssid, val, 64); ssid[63] = '\0';
        } else if (strcmp(key, "password") == 0) {
            strncpy(password, val, 64); password[63] = '\0';
        } else if (strcmp(key, "hostname") == 0) {
            strncpy(hostname, val, 64); hostname[63] = '\0';
        }
    }
    f_close(&f);
    return true;
}

/* --- directory listing -------------------------------------------------- */

int sd_list_dir(const char *path, char names[][24], uint32_t *sizes,
                bool *is_dir, int max_entries, int offset) {
    if (!sd_initialized || !path) return 0;

    DIR dir;
    FILINFO fno;
    if (f_opendir(&dir, path) != FR_OK) return 0;

    int count   = 0;
    int skipped = 0;

    while (count < max_entries) {
        FRESULT fr = f_readdir(&dir, &fno);
        if (fr != FR_OK) break;
        if (fno.fname[0] == '\0') break;   /* end of directory */

        if (skipped < offset) {
            skipped++;
            continue;
        }

        strncpy(names[count], fno.fname, 23);
        names[count][23] = '\0';
        sizes[count]  = (uint32_t)fno.fsize;
        is_dir[count] = (fno.fattrib & AM_DIR) != 0;
        count++;
    }

    f_closedir(&dir);
    return count;
}

/* --- boot-time diagnostic: print directory listing to USB serial ------- */

void sd_print_dir(const char *path) {
    if (!path) path = "/";

    if (!sd_initialized) {
        printf("[SD] cannot list '%s' - card not mounted\n", path);
        return;
    }

    DIR dir;
    FILINFO fno;
    FRESULT fr = f_opendir(&dir, path);
    if (fr != FR_OK) {
        printf("[SD] f_opendir('%s') failed: %d\n", path, (int)fr);
        return;
    }

    /* Get volume info (free/total space) - best effort, don't block on failure */
    FATFS *fs = NULL;
    DWORD free_clusters = 0;
    uint32_t total_kb = 0, free_kb = 0;
    if (f_getfree("", &free_clusters, &fs) == FR_OK && fs) {
        /* sectors_per_cluster * 512 bytes per sector / 1024 = KB per cluster */
        uint32_t kb_per_cluster = fs->csize / 2;
        total_kb = (fs->n_fatent - 2) * kb_per_cluster;
        free_kb  = free_clusters * kb_per_cluster;
    }

    printf("[SD] === Listing '%s' ===\n", path);
    if (total_kb) {
        printf("[SD] Volume: %lu KB total, %lu KB free\n",
               (unsigned long)total_kb, (unsigned long)free_kb);
    }

    int file_count = 0, dir_count = 0;
    uint64_t total_bytes = 0;

    while (true) {
        fr = f_readdir(&dir, &fno);
        if (fr != FR_OK || fno.fname[0] == '\0') break;

        if (fno.fattrib & AM_DIR) {
            printf("[SD]   <DIR>         %s/\n", fno.fname);
            dir_count++;
        } else {
            printf("[SD]   %10llu  %s\n",
                   (unsigned long long)fno.fsize, fno.fname);
            file_count++;
            total_bytes += fno.fsize;
        }
    }

    f_closedir(&dir);

    printf("[SD] === %d file(s), %d dir(s), %llu bytes total ===\n",
           file_count, dir_count, (unsigned long long)total_bytes);
}

/* --- file write (firmware / wifi.cfg / file upload) -------------------- */

int32_t sd_write_file_start(const char *path) {
    if (!sd_initialized || !path) return -1;

    /* If a previous write was never closed, close it now so we don't leak
     * a FIL slot. */
    if (write_open) {
        f_close(&write_fil);
        write_open = false;
    }

    FRESULT fr = f_open(&write_fil, path, FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK) {
        printf("[SD] f_open(%s, WRITE) failed: %d\n", path, (int)fr);
        return -1;
    }
    write_open = true;
    return 0;
}

int32_t sd_write_file_chunk(const uint8_t *data, uint32_t len) {
    if (!sd_initialized || !write_open || !data) return -1;

    UINT bw = 0;
    FRESULT fr = f_write(&write_fil, data, (UINT)len, &bw);
    if (fr != FR_OK) return -1;
    return (int32_t)bw;
}

int32_t sd_write_file_finish(void) {
    if (!sd_initialized) return -1;
    if (!write_open) return 0;   /* Nothing to do; treat as success */

    FRESULT fr = f_close(&write_fil);
    write_open = false;
    return (fr == FR_OK) ? 0 : -1;
}

bool sd_rename_file(const char *old_path, const char *new_path) {
    if (!sd_initialized || !old_path || !new_path) return false;
    return (f_rename(old_path, new_path) == FR_OK);
}

bool sd_delete_file(const char *path) {
    if (!sd_initialized || !path) return false;
    return (f_unlink(path) == FR_OK);
}
