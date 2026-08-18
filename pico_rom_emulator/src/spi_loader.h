#ifndef SPI_LOADER_H
#define SPI_LOADER_H

#include <stdint.h>
#include <stdbool.h>

// Initialize SPI0 hardware for FPGA communication (10MHz, Mode 0)
void spi_loader_init(void);

// Send PING command, return true if FPGA responds with 0xA5
bool spi_ping(void);

// Write data to shared BRAM at word address
// addr: 13-bit word address (0-8191 for 32KB)
// data: byte array to write
// len: number of bytes (packed into 32-bit words, little-endian)
void spi_write_bram(uint16_t addr, const uint8_t *data, uint16_t len);

// Read data from shared BRAM at word address
// addr: 13-bit word address
// buf: buffer to receive data
// len: number of bytes to read
void spi_read_bram(uint16_t addr, uint8_t *buf, uint16_t len);

// Read 4-byte status word from FPGA
uint32_t spi_read_status(void);

#endif
