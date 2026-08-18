/* hw_config.c - Hardware configuration for FatFs_SPI (no-OS-FatFS by Carl Kugler)
 *
 * Defines the SPI instance and SD card socket used by the FatFs driver.
 *
 * Pico W ROM Emulator wiring (SD card on SPI1):
 *   GP10 = SCK
 *   GP11 = MOSI
 *   GP12 = MISO
 *   GP13 = CS (slave select)
 *
 * No physical card-detect line is wired — we rely on mount-time detection.
 */

#include <string.h>
//
#include "pico/stdlib.h"  /* count_of(), pico types */
#include "my_debug.h"
#include "hw_config.h"
#include "ff.h"      /* Obtains integer types */
#include "diskio.h"  /* Declarations of disk functions */

/* --- SPI bus(es) -------------------------------------------------------- */
static spi_t spis[] = {
    {
        .hw_inst   = spi1,          // Pico SPI1 peripheral
        .miso_gpio = 12,            // GP12
        .mosi_gpio = 11,            // GP11
        .sck_gpio  = 10,            // GP10
        .baud_rate = 1000 * 1000,   // 1 MHz (very conservative for breadboard wiring)
        // .baud_rate = 12500 * 1000, // 12.5 MHz for short/clean wiring
    }
};

/* --- SD card socket(s) -------------------------------------------------- */
static sd_card_t sd_cards[] = {
    {
        .pcName             = "0:",        // FatFs logical drive name
        .spi                = &spis[0],    // Pointer to spis[] above
        .ss_gpio            = 13,          // GP13 chip-select
        .use_card_detect    = false,       // No card-detect line wired
        .card_detect_gpio   = 0,
        .card_detected_true = 0,
        .set_drive_strength = false,
    }
};

/* --- Required accessor callbacks --------------------------------------- */
size_t sd_get_num(void) { return count_of(sd_cards); }
sd_card_t *sd_get_by_num(size_t num) {
    if (num < sd_get_num()) {
        return &sd_cards[num];
    }
    return NULL;
}

size_t spi_get_num(void) { return count_of(spis); }
spi_t *spi_get_by_num(size_t num) {
    if (num < spi_get_num()) {
        return &spis[num];
    }
    return NULL;
}

/* [] END OF FILE */
