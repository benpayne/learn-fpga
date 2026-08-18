// Pico W ROM Emulator - Main Entry Point
// Core 0: WiFi stack + HTTP server (future)
// Core 1: SPI master + boot sequencer + file server

#include <stdio.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/cyw43_arch.h"
#include "hardware/spi.h"
#include "hardware/gpio.h"
#include "spi_loader.h"
#include "sd_storage.h"
#include "boot_manager.h"
#include "web_server.h"
#include "file_server.h"
#include "serial_bridge.h"

// Pin definitions
#define PIN_SPI0_RX    16  // MISO from FPGA
#define PIN_SPI0_CS    17  // CS to FPGA
#define PIN_SPI0_SCK   18  // SCK to FPGA
#define PIN_SPI0_TX    19  // MOSI to FPGA
#define PIN_READY      20  // Input: FPGA boot stub ready
#define PIN_RESET_N    21  // Output: FPGA reset (active low)
#define PIN_CMD_IRQ    22  // Input: FPGA CPU has command

// SD card on SPI1
#define PIN_SD_SCK     10
#define PIN_SD_MOSI    11
#define PIN_SD_MISO    12
#define PIN_SD_CS      13

// Core 1 entry point: SPI master + boot + file server
static void core1_entry(void) {
    // Give core 0 a moment to bring up USB serial so we see these messages.
    sleep_ms(2000);
    printf("[CORE1] starting\n");

    // Initialize hardware drivers
    spi_loader_init();
    sd_init();

    // Diagnostic: list the SD card's root directory so the user can
    // verify the card is wired/formatted correctly and contains the
    // expected files (wifi.cfg, /firmware/current.bin, /bin/...)
    sd_print_dir("/");
    sd_print_dir("/firmware");
    sd_print_dir("/bin");

    // Boot the FPGA (load firmware from SD, write to shared BRAM, release reset)
    if (!boot_sequence()) {
        printf("[CORE1] Boot sequence failed\n");
    }

    // Run the file server (polls CMD_IRQ, dispatches SPI mailbox commands)
    // Also checks inter-core FIFO for reset requests from web server
    file_server_loop();

    // file_server_loop() should never return, but just in case:
    while (true) {
        tight_loop_contents();
    }
}

int main(void) {
    stdio_init_all();

    // Configure control pins
    gpio_init(PIN_READY);
    gpio_set_dir(PIN_READY, GPIO_IN);

    gpio_init(PIN_RESET_N);
    gpio_set_dir(PIN_RESET_N, GPIO_OUT);
    gpio_put(PIN_RESET_N, 1);  // Don't reset FPGA yet

    gpio_init(PIN_CMD_IRQ);
    gpio_set_dir(PIN_CMD_IRQ, GPIO_IN);

    // Launch core 1
    multicore_launch_core1(core1_entry);

    // Core 0: WiFi + HTTP server
    if (!web_server_init()) {
        printf("[CORE0] WiFi init failed, running without web UI\n");
    }

    // Initialize serial bridge (UART capture of FPGA output)
    serial_bridge_init();

    while (true) {
        web_server_poll();       // HTTP request handling (also pumps WiFi)
        serial_bridge_poll();    // Capture FPGA serial output into buffer
        sleep_ms(1);
    }

    return 0;
}
