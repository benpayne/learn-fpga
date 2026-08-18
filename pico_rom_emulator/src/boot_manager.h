#ifndef BOOT_MANAGER_H
#define BOOT_MANAGER_H

#include <stdbool.h>

// Execute the full FPGA boot sequence:
// 1. Assert FPGA reset (hold low)
// 2. Load firmware from SD card (/firmware/current.bin)
// 3. Write firmware into shared BRAM in chunks via SPI
// 4. Set mailbox status to DONE after each chunk
// 5. Release FPGA reset
// 6. Wait for READY pin from boot stub
// Returns true on success
bool boot_sequence(void);

// Reset FPGA only (no firmware reload)
// Useful when BRAM already has valid firmware
void fpga_reset(void);

// Check if FPGA is ready (READY pin high)
bool fpga_is_ready(void);

#endif
