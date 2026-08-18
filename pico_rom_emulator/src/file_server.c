#include "file_server.h"
#include "mailbox_protocol.h"
#include "spi_loader.h"
#include "sd_storage.h"

#include "pico/stdlib.h"
#include <string.h>
#include <stdio.h>

#define CMD_IRQ_PIN  22

// --------------------------------------------------------------------------
// Mailbox helpers — convert byte offsets to BRAM word addresses
// --------------------------------------------------------------------------

static void mb_write_u32(uint16_t byte_offset, uint32_t value) {
    uint16_t word_addr = byte_offset / 4;
    spi_write_bram(word_addr, (const uint8_t *)&value, 4);
}

static uint32_t mb_read_u32(uint16_t byte_offset) {
    uint32_t value = 0;
    uint16_t word_addr = byte_offset / 4;
    spi_read_bram(word_addr, (uint8_t *)&value, 4);
    return value;
}

static void mb_read_bytes(uint16_t byte_offset, uint8_t *buf, uint16_t len) {
    uint16_t word_addr = byte_offset / 4;
    spi_read_bram(word_addr, buf, len);
}

static void mb_write_bytes(uint16_t byte_offset, const uint8_t *buf, uint16_t len) {
    uint16_t word_addr = byte_offset / 4;
    spi_write_bram(word_addr, buf, len);
}

// --------------------------------------------------------------------------
// Path prefix handling
// --------------------------------------------------------------------------

// Strip "/vdisk/" prefix. Returns pointer into path, or NULL if prefix missing.
static const char *strip_vdisk_prefix(const char *path) {
    if (strncmp(path, "/vdisk/", 7) == 0) {
        // Return "/" + remainder, e.g. "/vdisk/bin/hello.bin" -> "/bin/hello.bin"
        return path + 6;
    }
    if (strcmp(path, "/vdisk") == 0) {
        return "/";
    }
    return NULL;
}

// --------------------------------------------------------------------------
// Currently open file state
// --------------------------------------------------------------------------

static char   open_path[MB_FILENAME_MAX + 1];
static bool   file_is_open = false;
static int32_t open_file_size = 0;

// --------------------------------------------------------------------------
// Command handlers
// --------------------------------------------------------------------------

static void cmd_open(void) {
    char filename[MB_FILENAME_MAX + 1];
    memset(filename, 0, sizeof(filename));
    mb_read_bytes(MB_CMD_FILENAME, (uint8_t *)filename, MB_FILENAME_MAX);
    filename[MB_FILENAME_MAX] = '\0';

    const char *sd_path = strip_vdisk_prefix(filename);
    if (!sd_path) {
        mb_write_u32(MB_ERROR_CODE, ERR_NOT_FOUND);
        mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
        return;
    }

    int32_t size = sd_file_size(sd_path);
    if (size < 0) {
        mb_write_u32(MB_ERROR_CODE, ERR_NOT_FOUND);
        mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
        return;
    }

    // Store internally
    strncpy(open_path, sd_path, sizeof(open_path) - 1);
    open_path[sizeof(open_path) - 1] = '\0';
    file_is_open = true;
    open_file_size = size;

    // Write results
    mb_write_u32(MB_FILE_SIZE, (uint32_t)size);
    mb_write_u32(MB_ERROR_CODE, ERR_NONE);
    mb_write_u32(MB_CMD_STATUS, STATUS_DONE);
}

static void cmd_read(void) {
    if (!file_is_open) {
        mb_write_u32(MB_ERROR_CODE, ERR_NO_FILE_OPEN);
        mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
        return;
    }

    uint32_t offset = mb_read_u32(MB_CMD_OFFSET);
    uint32_t length = mb_read_u32(MB_CMD_LENGTH);

    // Clamp to buffer size
    if (length > MB_DATA_BUFFER_SIZE) {
        length = MB_DATA_BUFFER_SIZE;
    }

    // Read from SD into a local buffer, then write to shared BRAM.
    // Process in chunks to limit stack usage.
    static uint8_t chunk_buf[512];
    uint32_t total_read = 0;
    uint32_t remaining = length;
    uint32_t file_offset = offset;
    uint16_t bram_offset = MB_DATA_BUFFER;

    while (remaining > 0) {
        uint32_t chunk = remaining;
        if (chunk > sizeof(chunk_buf))
            chunk = sizeof(chunk_buf);

        int32_t got = sd_read_file(open_path, chunk_buf, file_offset, chunk);
        if (got < 0) {
            mb_write_u32(MB_ERROR_CODE, ERR_IO);
            mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
            return;
        }
        if (got == 0)
            break;

        mb_write_bytes(bram_offset, chunk_buf, (uint16_t)got);
        total_read += got;
        file_offset += got;
        bram_offset += got;
        remaining -= got;

        if (got < (int32_t)chunk)
            break;  // Short read — hit EOF
    }

    // Determine EOF flag
    uint32_t flags = 0;
    if ((offset + total_read) >= (uint32_t)open_file_size) {
        flags |= FLAG_EOF;
    }

    mb_write_u32(MB_ACTUAL_LENGTH, total_read);
    mb_write_u32(MB_FLAGS, flags);
    mb_write_u32(MB_ERROR_CODE, ERR_NONE);
    mb_write_u32(MB_CMD_STATUS, STATUS_DONE);
}

static void cmd_close(void) {
    file_is_open = false;
    open_path[0] = '\0';
    open_file_size = 0;

    mb_write_u32(MB_ERROR_CODE, ERR_NONE);
    mb_write_u32(MB_CMD_STATUS, STATUS_DONE);
}

static void cmd_dir(void) {
    char filename[MB_FILENAME_MAX + 1];
    memset(filename, 0, sizeof(filename));
    mb_read_bytes(MB_CMD_FILENAME, (uint8_t *)filename, MB_FILENAME_MAX);
    filename[MB_FILENAME_MAX] = '\0';

    const char *sd_path = strip_vdisk_prefix(filename);
    if (!sd_path) {
        mb_write_u32(MB_ERROR_CODE, ERR_NOT_FOUND);
        mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
        return;
    }

    // Read directory entries from SD
    char     names[DIR_ENTRIES_MAX][24];
    uint32_t sizes[DIR_ENTRIES_MAX];
    bool     is_dir[DIR_ENTRIES_MAX];

    int count = sd_list_dir(sd_path, names, sizes, is_dir, DIR_ENTRIES_MAX, 0);
    if (count < 0) {
        mb_write_u32(MB_ERROR_CODE, ERR_NOT_FOUND);
        mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
        return;
    }

    // Pack into dir_entry_t format and write to BRAM
    dir_entry_t entries[DIR_ENTRIES_MAX];
    memset(entries, 0, sizeof(entries));

    for (int i = 0; i < count; i++) {
        strncpy(entries[i].name, names[i], DIR_ENTRY_NAME_LEN - 1);
        entries[i].name[DIR_ENTRY_NAME_LEN - 1] = '\0';
        entries[i].size = sizes[i];
        entries[i].flags = is_dir[i] ? DIR_FLAG_IS_DIR : 0;
    }

    mb_write_bytes(MB_DIR_ENTRY_BUF, (const uint8_t *)entries,
                   count * DIR_ENTRY_SIZE);

    mb_write_u32(MB_ACTUAL_LENGTH, (uint32_t)count);
    mb_write_u32(MB_ERROR_CODE, ERR_NONE);
    mb_write_u32(MB_CMD_STATUS, STATUS_DONE);
}

static void cmd_stat(void) {
    char filename[MB_FILENAME_MAX + 1];
    memset(filename, 0, sizeof(filename));
    mb_read_bytes(MB_CMD_FILENAME, (uint8_t *)filename, MB_FILENAME_MAX);
    filename[MB_FILENAME_MAX] = '\0';

    const char *sd_path = strip_vdisk_prefix(filename);
    if (!sd_path) {
        mb_write_u32(MB_ERROR_CODE, ERR_NOT_FOUND);
        mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
        return;
    }

    int32_t size = sd_file_size(sd_path);
    if (size < 0) {
        mb_write_u32(MB_ERROR_CODE, ERR_NOT_FOUND);
        mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
        return;
    }

    mb_write_u32(MB_FILE_SIZE, (uint32_t)size);
    mb_write_u32(MB_ERROR_CODE, ERR_NONE);
    mb_write_u32(MB_CMD_STATUS, STATUS_DONE);
}

// --------------------------------------------------------------------------
// Main loop
// --------------------------------------------------------------------------

void file_server_loop(void) {
    // Configure CMD_IRQ pin as input
    gpio_init(CMD_IRQ_PIN);
    gpio_set_dir(CMD_IRQ_PIN, GPIO_IN);
    gpio_pull_down(CMD_IRQ_PIN);

    bool last_irq = false;

    while (true) {
        // Poll for rising edge on CMD_IRQ
        bool irq_level = gpio_get(CMD_IRQ_PIN);
        if (irq_level && !last_irq) {
            // Rising edge detected — read the command opcode
            uint32_t opcode = mb_read_u32(MB_CMD_OPCODE);

            // Acknowledge: write BUSY immediately
            mb_write_u32(MB_CMD_STATUS, STATUS_BUSY);

            // Dispatch
            switch (opcode) {
                case CMD_OPEN:  cmd_open();  break;
                case CMD_READ:  cmd_read();  break;
                case CMD_CLOSE: cmd_close(); break;
                case CMD_DIR:   cmd_dir();   break;
                case CMD_STAT:  cmd_stat();  break;
                default:
                    mb_write_u32(MB_ERROR_CODE, ERR_INVALID_CMD);
                    mb_write_u32(MB_CMD_STATUS, STATUS_ERROR);
                    break;
            }
        }
        last_irq = irq_level;

        // Brief yield to avoid busy-spinning at full speed
        tight_loop_contents();
    }
}
