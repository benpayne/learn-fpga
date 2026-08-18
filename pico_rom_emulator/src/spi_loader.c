#include "spi_loader.h"
#include "mailbox_protocol.h"
#include "hardware/spi.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"

// Pin definitions (from main.c, but repeated here for clarity)
#define SPI_PORT    spi0
#define PIN_MISO    16
#define PIN_CS      17
#define PIN_SCK     18
#define PIN_MOSI    19

#define SPI_FREQ_HZ (10 * 1000 * 1000)  // 10 MHz

static inline void cs_select(void) {
    gpio_put(PIN_CS, 0);
}

static inline void cs_deselect(void) {
    gpio_put(PIN_CS, 1);
    // Inter-transaction gap: >=80ns (2 FPGA clock cycles at 25MHz)
    // busy_wait_us(1) is more than enough
    busy_wait_us(1);
}

void spi_loader_init(void) {
    // Initialize SPI0 at 10MHz, Mode 0
    spi_init(SPI_PORT, SPI_FREQ_HZ);
    spi_set_format(SPI_PORT, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

    // Configure pins
    gpio_set_function(PIN_MISO, GPIO_FUNC_SPI);
    gpio_set_function(PIN_SCK,  GPIO_FUNC_SPI);
    gpio_set_function(PIN_MOSI, GPIO_FUNC_SPI);

    // CS is manual GPIO (not hardware CS)
    gpio_init(PIN_CS);
    gpio_set_dir(PIN_CS, GPIO_OUT);
    gpio_put(PIN_CS, 1);  // Deselected
}

bool spi_ping(void) {
    uint8_t tx[2] = {SPI_CMD_PING, 0x00};  // Opcode + 1 dummy to clock out response
    uint8_t rx[2] = {0, 0};

    cs_select();
    spi_write_read_blocking(SPI_PORT, tx, rx, 2);
    cs_deselect();

    // Response byte is in rx[1] (MISO during 2nd byte)
    return (rx[1] == SPI_PING_RESPONSE);
}

void spi_write_bram(uint16_t addr, const uint8_t *data, uint16_t len) {
    uint8_t header[3];
    header[0] = SPI_CMD_WRITE_BRAM;
    header[1] = (addr >> 8) & 0xFF;  // addr_hi
    header[2] = addr & 0xFF;         // addr_lo

    cs_select();
    spi_write_blocking(SPI_PORT, header, 3);
    spi_write_blocking(SPI_PORT, data, len);
    cs_deselect();
}

void spi_read_bram(uint16_t addr, uint8_t *buf, uint16_t len) {
    // Header: opcode + addr_hi + addr_lo + len_hi + len_lo
    uint8_t header[5];
    header[0] = SPI_CMD_READ_BRAM;
    header[1] = (addr >> 8) & 0xFF;
    header[2] = addr & 0xFF;
    header[3] = (len >> 8) & 0xFF;
    header[4] = len & 0xFF;

    cs_select();
    // Send header (ignore MISO during header)
    spi_write_blocking(SPI_PORT, header, 5);
    // Clock out data by sending dummy bytes, read MISO
    uint8_t dummy = 0x00;
    for (uint16_t i = 0; i < len; i++) {
        spi_write_read_blocking(SPI_PORT, &dummy, &buf[i], 1);
    }
    cs_deselect();
}

uint32_t spi_read_status(void) {
    uint8_t tx[5] = {SPI_CMD_STATUS, 0, 0, 0, 0};
    uint8_t rx[5] = {0};

    cs_select();
    spi_write_read_blocking(SPI_PORT, tx, rx, 5);
    cs_deselect();

    // Status bytes in rx[1..4], little-endian
    return (uint32_t)rx[1] | ((uint32_t)rx[2] << 8) |
           ((uint32_t)rx[3] << 16) | ((uint32_t)rx[4] << 24);
}
