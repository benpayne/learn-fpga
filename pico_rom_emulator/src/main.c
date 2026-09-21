/*
 * main.c — Pico as an SD card on rosco_m68k's SPI bus.
 *
 *   core1  owns the wire. Nothing else runs there: sd_slave_poll() must be
 *          called continuously, and rosco's chip select can go low at any
 *          moment without warning.
 *   core0  owns WiFi, the web UI and the USB console — everything that can
 *          afford to be interrupted.
 *
 * The 001 branch's FPGA-facing pieces (spi_loader, boot_manager, file_server)
 * are gone: this branch talks to a 68k over an SD card interface, not to an
 * ECP5 over a mailbox. sd_storage/web_server/serial_bridge are inherited
 * unchanged.
 *
 * WIRING — rosco r1.23, J4, the standard 6-pin SD pinout:
 *
 *     J4        Pico            direction
 *     CS     -> GP21            rosco -> Pico   LEVEL SHIFT REQUIRED
 *     SCK    -> GP19            rosco -> Pico   LEVEL SHIFT REQUIRED
 *     MOSI   -> GP18            rosco -> Pico   LEVEL SHIFT REQUIRED
 *     MISO   <- GP20            Pico -> rosco   direct is fine
 *     VCC       (do NOT tie the Pico's supply to rosco's 5V rail)
 *     GND    -- GND             common ground, required
 *
 * rosco runs 5V logic and RP2040 GPIO is not 5V tolerant, so the three
 * rosco-driven lines must come down through shifters. MISO can go back up
 * directly: 3.3V clears the MFP's 2.0V TTL input-high threshold.
 * See specs/006-rosco-sd-emulator/research.md R7.
 *
 * GP18/GP19 are adjacent because the PIO program addresses SCK relative to
 * the MOSI base; see sd_slave.pio.
 */

#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"

#include "sd_storage.h"
#include "sd_image.h"
#include "sd_emu.h"
#include "sd_slave.h"
#include "web_server.h"
#include "serial_bridge.h"

static sd_emu_t   emu;
static sd_slave_t slave;

/* Set once core1 has the wire up, so core0 can report status without reaching
 * into core1's state. */
static volatile bool slave_running = false;

bool rosco_sd_is_running(void) {
    return slave_running;
}

uint32_t rosco_sd_image_blocks(void) {
    return sd_image_num_blocks();
}

/* ---------------------------------------------------------------- core 1 */

static void core1_entry(void) {
    /* Let core0 bring USB serial up first, or these messages vanish. */
    sleep_ms(2000);
    printf("[CORE1] SD card emulator starting\n");

    if (!sd_init()) {
        printf("[CORE1] SD card init failed - nothing to serve\n");
    } else {
        sd_print_dir("/");
        sd_print_dir("/rosco");
    }

    if (!sd_image_open()) {
        printf("[CORE1] no disk image at %s; rosco will see an empty card\n",
               SD_IMAGE_PATH);
    }

    sd_emu_init(&emu, sd_image_read_block, NULL, sd_image_num_blocks());

    if (!sd_slave_init(&slave, pio0, &emu)) {
        printf("[CORE1] no PIO state machine available - cannot continue\n");
        while (true) {
            tight_loop_contents();
        }
    }

    printf("[CORE1] serving %u blocks on GP%d/%d/%d, CS GP%d\n",
           sd_image_num_blocks(),
           SD_SLAVE_PIN_MOSI, SD_SLAVE_PIN_SCK, SD_SLAVE_PIN_MISO,
           SD_SLAVE_PIN_CS);
    slave_running = true;

    /* The hot loop. sd_slave_poll() never blocks, and sd_image_service() does
     * nothing unless a swap is pending and the bus has gone quiet - so the
     * cost of checking it every pass is a compare against a flag. */
    while (true) {
        sd_slave_poll(&slave);
        sd_image_service(slave.cs_active);
    }
}

/* ---------------------------------------------------------------- core 0 */

int main(void) {
    stdio_init_all();

    multicore_launch_core1(core1_entry);

    if (!web_server_init()) {
        printf("[CORE0] WiFi init failed, running without web UI\n");
    }

    serial_bridge_init();

    while (true) {
        web_server_poll();
        serial_bridge_poll();
        sleep_ms(1);
    }

    return 0;
}
