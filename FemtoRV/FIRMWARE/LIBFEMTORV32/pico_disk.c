#include "pico_disk.h"
#include "mailbox_protocol.h"
#include "femtorv32.h"
#include <string.h>

// Direct mailbox field access via memory-mapped shared BRAM
#define MB_U32(offset) (*(volatile uint32_t*)(SHARED_BRAM_BASE + (offset)))
#define MB_PTR(offset) ((volatile char*)(SHARED_BRAM_BASE + (offset)))

// Pulse cmd_irq to notify Pico
static void pulse_cmd_irq(void) {
    IO_OUT(IO_SPI_LOADER, IO_SPI_LOADER_CMD_IRQ);
}

// Wait for Pico to finish processing (poll cmd_status)
// Returns status value (STATUS_DONE or STATUS_ERROR)
static uint32_t wait_for_completion(void) {
    // Brief spin - Pico typically responds in <1ms
    while (1) {
        uint32_t status = MB_U32(MB_CMD_STATUS);
        if (status == STATUS_DONE || status == STATUS_ERROR) {
            return status;
        }
    }
}

int32_t pico_open(const char *path) {
    // Write filename to mailbox
    volatile char *mb_name = MB_PTR(MB_CMD_FILENAME);
    int i;
    for (i = 0; path[i] && i < MB_FILENAME_MAX; i++) {
        mb_name[i] = path[i];
    }
    mb_name[i] = '\0';

    // Write command
    MB_U32(MB_CMD_OPCODE) = CMD_OPEN;

    // Signal Pico
    pulse_cmd_irq();

    // Wait for response
    if (wait_for_completion() == STATUS_ERROR) {
        return -1;
    }

    return (int32_t)MB_U32(MB_FILE_SIZE);
}

int32_t pico_read(void *dest, uint32_t offset, uint32_t length) {
    if (length > MB_DATA_BUFFER_SIZE) {
        length = MB_DATA_BUFFER_SIZE;
    }

    MB_U32(MB_CMD_OFFSET) = offset;
    MB_U32(MB_CMD_LENGTH) = length;
    MB_U32(MB_CMD_OPCODE) = CMD_READ;

    pulse_cmd_irq();

    if (wait_for_completion() == STATUS_ERROR) {
        return -1;
    }

    uint32_t actual = MB_U32(MB_ACTUAL_LENGTH);

    // Copy data buffer to destination (word-aligned copy for SDRAM)
    volatile uint32_t *src = (volatile uint32_t*)(SHARED_BRAM_BASE + MB_DATA_BUFFER);
    uint32_t *dst = (uint32_t*)dest;
    uint32_t words = (actual + 3) / 4;
    for (uint32_t i = 0; i < words; i++) {
        dst[i] = src[i];
    }

    return (int32_t)actual;
}

void pico_close(void) {
    MB_U32(MB_CMD_OPCODE) = CMD_CLOSE;
    pulse_cmd_irq();
    wait_for_completion();
}

int pico_readdir(const char *path, pico_dirent_t *entries, int max_entries, int offset) {
    // Write path
    volatile char *mb_name = MB_PTR(MB_CMD_FILENAME);
    int i;
    for (i = 0; path[i] && i < MB_FILENAME_MAX; i++) {
        mb_name[i] = path[i];
    }
    mb_name[i] = '\0';

    MB_U32(MB_CMD_OFFSET) = offset;  // Entry offset for pagination
    MB_U32(MB_CMD_OPCODE) = CMD_DIR;

    pulse_cmd_irq();

    if (wait_for_completion() == STATUS_ERROR) {
        return -1;
    }

    int count = (int)MB_U32(MB_ACTUAL_LENGTH);
    if (count > max_entries) count = max_entries;
    if (count > DIR_ENTRIES_MAX) count = DIR_ENTRIES_MAX;

    // Copy directory entries from BRAM
    volatile uint32_t *src = (volatile uint32_t*)(SHARED_BRAM_BASE + MB_DIR_ENTRY_BUF);
    for (int e = 0; e < count; e++) {
        // Each entry is 32 bytes = 8 words
        uint32_t *dst = (uint32_t*)&entries[e];
        for (int w = 0; w < 8; w++) {
            dst[w] = src[e * 8 + w];
        }
    }

    return count;
}

int32_t pico_stat(const char *path) {
    volatile char *mb_name = MB_PTR(MB_CMD_FILENAME);
    int i;
    for (i = 0; path[i] && i < MB_FILENAME_MAX; i++) {
        mb_name[i] = path[i];
    }
    mb_name[i] = '\0';

    MB_U32(MB_CMD_OPCODE) = CMD_STAT;
    pulse_cmd_irq();

    if (wait_for_completion() == STATUS_ERROR) {
        return -1;
    }

    return (int32_t)MB_U32(MB_FILE_SIZE);
}

int pico_disk_available(void) {
    return (IO_IN(IO_SPI_LOADER) & IO_SPI_LOADER_PICO_CONN) ? 1 : 0;
}
