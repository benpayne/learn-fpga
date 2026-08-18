#ifndef MAILBOX_PROTOCOL_H
#define MAILBOX_PROTOCOL_H

#include <stdint.h>

// ============================================================================
// Shared BRAM base address (CPU side, memory-mapped)
// ============================================================================
#define SHARED_BRAM_BASE      0x100000
#define SHARED_BRAM_SIZE      8192      // 8KB (initial config; see NRV_SHARED_BRAM_SIZE in femtosoc config)

// ============================================================================
// Mailbox field offsets (from SHARED_BRAM_BASE)
// ============================================================================
#define MB_CMD_OPCODE         0x000   // 4 bytes - Command opcode (CPU writes)
#define MB_CMD_STATUS         0x004   // 4 bytes - Status (Pico writes)
#define MB_CMD_FILENAME       0x008   // 64 bytes - Null-terminated path (CPU writes)
#define MB_CMD_OFFSET         0x048   // 4 bytes - File offset (CPU writes)
#define MB_CMD_LENGTH         0x04C   // 4 bytes - Requested length (CPU writes)
#define MB_FILE_SIZE          0x050   // 4 bytes - Total file size (Pico writes)
#define MB_ACTUAL_LENGTH      0x054   // 4 bytes - Bytes transferred (Pico writes)
#define MB_ERROR_CODE         0x058   // 4 bytes - Error detail (Pico writes)
#define MB_FLAGS              0x05C   // 4 bytes - Misc flags (both)
#define MB_DIR_ENTRY_BUF      0x080   // 128 bytes - Directory entries (Pico writes)
#define MB_DATA_BUFFER        0x100   // File data payload (to end of shared BRAM)

#define MB_DATA_BUFFER_SIZE   (SHARED_BRAM_SIZE - MB_DATA_BUFFER)  // All space after mailbox header
#define MB_FILENAME_MAX       63      // Max filename length (null-terminated)

// ============================================================================
// Mailbox commands (CPU writes to MB_CMD_OPCODE)
// ============================================================================
#define CMD_OPEN              0x01    // Open file, returns file_size
#define CMD_READ              0x02    // Read chunk into data_buffer
#define CMD_WRITE             0x03    // Write data_buffer to file (future)
#define CMD_CLOSE             0x04    // Close current file
#define CMD_DIR               0x05    // List directory
#define CMD_STAT              0x06    // Get file info without opening
#define CMD_BOOT_LOAD         0x10    // Boot: Pico loads firmware chunk

// ============================================================================
// Status values (Pico writes to MB_CMD_STATUS)
// ============================================================================
#define STATUS_IDLE           0x00    // No command pending
#define STATUS_BUSY           0x01    // Pico is processing
#define STATUS_DONE           0x02    // Command complete, data ready
#define STATUS_ERROR          0xFF    // Error, see error_code

// ============================================================================
// Error codes (Pico writes to MB_ERROR_CODE)
// ============================================================================
#define ERR_NONE              0       // No error
#define ERR_NOT_FOUND         1       // File or directory not found
#define ERR_IO                2       // SD card I/O error
#define ERR_NO_SD             3       // SD card not inserted
#define ERR_NO_FILE_OPEN      4       // CMD_READ without prior CMD_OPEN
#define ERR_INVALID_CMD       5       // Unknown command opcode

// ============================================================================
// Flags (MB_FLAGS bitfield)
// ============================================================================
#define FLAG_EOF              (1 << 0)  // End of file reached

// ============================================================================
// Directory entry structure (in MB_DIR_ENTRY_BUF)
// ============================================================================
#define DIR_ENTRY_SIZE        32      // Bytes per entry
#define DIR_ENTRY_NAME_LEN    24      // Max name length (null-terminated)
#define DIR_ENTRIES_MAX       4       // Max entries per DIR response

#define DIR_FLAG_IS_DIR       (1 << 0)

typedef struct {
    char     name[DIR_ENTRY_NAME_LEN];  // Null-terminated filename
    uint32_t size;                       // File size in bytes
    uint32_t flags;                      // DIR_FLAG_IS_DIR, etc.
} dir_entry_t;

// ============================================================================
// SPI protocol opcodes (Pico SPI master <-> FPGA SPI slave hardware)
// ============================================================================
#define SPI_CMD_PING          0x01    // Returns 0xA5
#define SPI_CMD_WRITE_BRAM    0x02    // Write bytes to BRAM
#define SPI_CMD_READ_BRAM     0x03    // Read bytes from BRAM
#define SPI_CMD_STATUS        0x04    // Read 4-byte status

#define SPI_PING_RESPONSE     0xA5

// ============================================================================
// IO register bits (CPU side, at IO address bit 9)
// ============================================================================
#define IO_SPI_LOADER_READY_SET    (1 << 0)  // Write: drive READY pin high
#define IO_SPI_LOADER_CMD_IRQ      (1 << 1)  // Write: pulse CMD_IRQ to Pico
#define IO_SPI_LOADER_READY_STATUS (1 << 0)  // Read: READY pin state
#define IO_SPI_LOADER_PICO_CONN    (1 << 1)  // Read: Pico connected

#endif // MAILBOX_PROTOCOL_H
