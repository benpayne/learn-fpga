#include "boot_manager.h"
#include "spi_loader.h"
#include "sd_storage.h"
#include "mailbox_protocol.h"
#include "pico/stdlib.h"
#include "hardware/gpio.h"
#include <stdio.h>
#include <string.h>

#define PIN_READY   20
#define PIN_RESET_N 21

// Firmware paths on Pico's SD card
#define FW_PATH_CURRENT "/firmware/current.bin"
#define FW_PATH_BACKUP  "/firmware/backup.bin"

// Boot counter file for crash loop detection
#define BOOT_COUNT_PATH "/firmware/boot_count.txt"

// If boot count reaches this value, assume current firmware is broken
// and fall back to backup firmware.
#define BOOT_COUNT_THRESHOLD 3

// Maximum firmware size (limited by SDRAM space)
#define MAX_FW_SIZE (7 * 1024 * 1024)  // 7MB

// Data buffer size in shared BRAM (from mailbox protocol)
#define CHUNK_SIZE MB_DATA_BUFFER_SIZE  // ~31KB

void fpga_reset(void) {
    gpio_put(PIN_RESET_N, 0);  // Assert reset (active low)
    sleep_ms(10);               // Hold for 10ms
    gpio_put(PIN_RESET_N, 1);  // Release reset
}

bool fpga_is_ready(void) {
    return gpio_get(PIN_READY);
}

// Write a 32-bit value to a specific mailbox field via SPI
static void write_mailbox_u32(uint16_t byte_offset, uint32_t value) {
    uint8_t data[4];
    data[0] = (value >>  0) & 0xFF;
    data[1] = (value >>  8) & 0xFF;
    data[2] = (value >> 16) & 0xFF;
    data[3] = (value >> 24) & 0xFF;
    // Convert byte offset to word address for BRAM
    spi_write_bram(byte_offset / 4, data, 4);
}

// Read a 32-bit value from a specific mailbox field via SPI
static uint32_t read_mailbox_u32(uint16_t byte_offset) {
    uint8_t data[4];
    spi_read_bram(byte_offset / 4, data, 4);
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

// --- Boot count persistence (best-effort) ---

// Read current boot count from SD card. Returns 0 if file is missing
// or unreadable.
static uint32_t read_boot_count(void) {
    int32_t size = sd_file_size(BOOT_COUNT_PATH);
    if (size <= 0) {
        return 0;
    }
    uint8_t buf[4] = {0, 0, 0, 0};
    uint32_t to_read = (size < 4) ? (uint32_t)size : 4;
    int32_t n = sd_read_file(BOOT_COUNT_PATH, buf, 0, to_read);
    if (n <= 0) {
        return 0;
    }
    return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
           ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
}

// Persist boot count to SD card. Best-effort: if SD writes fail (or are
// stubbed out) we simply print a warning and carry on — we must never
// block the boot path on counter persistence.
static void write_boot_count(uint32_t count) {
    uint8_t buf[4];
    buf[0] = (count >>  0) & 0xFF;
    buf[1] = (count >>  8) & 0xFF;
    buf[2] = (count >> 16) & 0xFF;
    buf[3] = (count >> 24) & 0xFF;

    if (sd_write_file_start(BOOT_COUNT_PATH) != 0) {
        printf("[BOOT] WARN: could not open %s for write\n", BOOT_COUNT_PATH);
        return;
    }
    if (sd_write_file_chunk(buf, sizeof(buf)) < 0) {
        printf("[BOOT] WARN: boot count write failed\n");
        (void)sd_write_file_finish();
        return;
    }
    if (sd_write_file_finish() != 0) {
        printf("[BOOT] WARN: boot count close failed\n");
    }
}

// Load a firmware file from SD into the FPGA's shared BRAM.
//
// This performs the full load handshake:
//   - checks the file exists and is within size limits
//   - verifies SPI to the FPGA is alive
//   - streams the file to shared BRAM in chunks, driving the mailbox
//   - releases FPGA reset after the first chunk and waits for the boot
//     stub to consume each subsequent chunk
//   - after the last chunk, waits for the FPGA READY signal
//
// Returns true on successful boot, false if the file is missing/too big,
// SD reads fail, or the FPGA never becomes READY. On failure the caller
// is responsible for releasing FPGA reset; we leave it asserted.
static bool load_firmware_file(const char *path) {
    int32_t fw_size = sd_file_size(path);
    if (fw_size <= 0) {
        printf("[BOOT] Firmware not found: %s\n", path);
        return false;
    }
    if (fw_size > MAX_FW_SIZE) {
        printf("[BOOT] ERROR: Firmware too large: %d bytes (%s)\n",
               fw_size, path);
        return false;
    }
    printf("[BOOT] Firmware: %s (%d bytes)\n", path, fw_size);

    // Verify SPI connection to FPGA. SPI slave should be responsive even
    // during CPU reset (it's clocked by the system clock, which runs
    // during reset).
    if (!spi_ping()) {
        printf("[BOOT] ERROR: FPGA SPI not responding\n");
        return false;
    }
    printf("[BOOT] FPGA SPI connected\n");

    // Load firmware in chunks
    uint32_t offset = 0;
    uint8_t chunk_buf[CHUNK_SIZE];
    int chunk_num = 0;

    while (offset < (uint32_t)fw_size) {
        uint32_t remaining = fw_size - offset;
        uint32_t this_chunk = (remaining > CHUNK_SIZE) ? CHUNK_SIZE : remaining;

        // Read chunk from SD card
        int32_t bytes_read = sd_read_file(path, chunk_buf, offset, this_chunk);
        if (bytes_read <= 0) {
            printf("[BOOT] ERROR: SD read failed at offset %u\n", offset);
            return false;
        }

        // Write chunk to shared BRAM data buffer
        spi_write_bram(MB_DATA_BUFFER / 4, chunk_buf, bytes_read);

        // Set mailbox fields
        write_mailbox_u32(MB_FILE_SIZE, fw_size);
        write_mailbox_u32(MB_ACTUAL_LENGTH, bytes_read);

        // Set flags (EOF if this is the last chunk)
        uint32_t flags = 0;
        if (offset + bytes_read >= (uint32_t)fw_size) {
            flags |= FLAG_EOF;
        }
        write_mailbox_u32(MB_FLAGS, flags);

        // Set command and status
        write_mailbox_u32(MB_CMD_OPCODE, CMD_BOOT_LOAD);
        write_mailbox_u32(MB_CMD_STATUS, STATUS_DONE);

        chunk_num++;
        printf("[BOOT] Chunk %d: %u bytes at offset %u\n",
               chunk_num, bytes_read, offset);

        offset += bytes_read;

        // If not the last chunk, wait for boot stub to consume it
        if (offset < (uint32_t)fw_size) {
            // Release FPGA from reset on first chunk so boot stub can run
            if (chunk_num == 1) {
                gpio_put(PIN_RESET_N, 1);
                printf("[BOOT] FPGA reset released, waiting for boot stub\n");

                // Wait for READY pin (boot stub is running)
                uint32_t timeout = 0;
                while (!gpio_get(PIN_READY)) {
                    sleep_ms(1);
                    if (++timeout > 3000) {  // 3 second timeout
                        printf("[BOOT] ERROR: Boot stub not responding (no READY)\n");
                        return false;
                    }
                }
                printf("[BOOT] Boot stub ready\n");
            }

            // Wait for boot stub to set status back to IDLE
            uint32_t timeout = 0;
            while (true) {
                uint32_t status = read_mailbox_u32(MB_CMD_STATUS);
                if (status == STATUS_IDLE) break;
                sleep_ms(1);
                if (++timeout > 5000) {
                    printf("[BOOT] ERROR: Boot stub not consuming chunk\n");
                    return false;
                }
            }
        }
    }

    // Release FPGA from reset (if single chunk, this is the first release)
    if (chunk_num == 1) {
        gpio_put(PIN_RESET_N, 1);
        printf("[BOOT] FPGA reset released\n");
    }

    // Wait for READY pin
    uint32_t timeout = 0;
    while (!gpio_get(PIN_READY)) {
        sleep_ms(1);
        if (++timeout > 3000) {
            printf("[BOOT] WARNING: No READY signal after boot\n");
            return false;
        }
    }

    printf("[BOOT] Boot complete! (%d bytes in %d chunk(s))\n",
           fw_size, chunk_num);
    return true;
}

bool boot_sequence(void) {
    printf("[BOOT] Starting FPGA boot sequence\n");

    // Assert FPGA reset while we prepare the firmware load.
    gpio_put(PIN_RESET_N, 0);
    sleep_ms(10);

    // Crash-loop detection: if the previous boot(s) never reached the
    // "successful boot" point (where we reset the counter to 0), prefer
    // the backup firmware.
    uint32_t boot_count = read_boot_count();
    const char *fw_path = FW_PATH_CURRENT;

    if (boot_count >= BOOT_COUNT_THRESHOLD) {
        printf("[BOOT] Boot count %u — falling back to backup firmware\n",
               boot_count);
        fw_path = FW_PATH_BACKUP;
    }

    // Bump the counter before we try to boot. If this boot succeeds we
    // will reset it to zero below; if it doesn't, the increment sticks
    // and we'll eventually cross the threshold.
    write_boot_count(boot_count + 1);

    // Try the primary path.
    if (!load_firmware_file(fw_path)) {
        // If we weren't already using the backup, try it now.
        if (strcmp(fw_path, FW_PATH_BACKUP) != 0) {
            printf("[BOOT] Primary firmware failed, trying backup\n");

            // Re-assert reset before the second attempt so the FPGA
            // starts the new load cleanly.
            gpio_put(PIN_RESET_N, 0);
            sleep_ms(10);

            if (!load_firmware_file(FW_PATH_BACKUP)) {
                // Both firmwares failed — release reset and halt.
                gpio_put(PIN_RESET_N, 1);
                return false;
            }
        } else {
            // Backup was the only thing we tried and it failed.
            gpio_put(PIN_RESET_N, 1);
            return false;
        }
    }

    // Successful boot — reset the crash-loop counter.
    write_boot_count(0);
    return true;
}
