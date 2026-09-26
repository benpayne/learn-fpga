#include "rosco_reset.h"

#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/gpio.h"
#include "hardware/structs/sio.h"
#include "hardware/structs/padsbank0.h"
#include "hardware/structs/iobank0.h"

static uint32_t reset_count = 0;

/*
 * Default: assert LOW, and DRIVE the idle level high rather than leaving the pin
 * high-Z.
 *
 * High-Z relies on the level-shifter module's 10k pull-up to hold its low side
 * up and the channel off. Measured on this bench, that was not enough: with the
 * pin provably released (GET /reset/state showed no output enable, no pulls,
 * reading high) rosco was held in reset, and it booted the instant the mode was
 * switched to drive the idle level. Disconnecting the module's high side freed it
 * too, which located the hold downstream of the pin rather than at it.
 *
 * 3.3V actively applied to the channel's low side keeps the FET off where 10k
 * did not. This is also the safe default for a bare transistor, whose base must
 * never float.
 */
static bool mode_assert_high = !ROSCO_RESET_ACTIVE_LOW;
static bool mode_idle_drive  = true;

static bool asserting_level(void) { return mode_assert_high; }
static bool idle_level(void)      { return !mode_assert_high; }

/* Idle state: high-impedance input.
 *
 * For the active-low level-shifter wiring, the module's own 10k pull-up to 3.3V
 * then holds the channel off. For the active-high transistor wiring, its gate
 * pulldown does. Either way rosco is never held in reset because the Pico is
 * unpowered or rebooting, which would be a spectacular way to make this worse. */
static void release(void) {
    if (mode_idle_drive) {
        /* Hold the non-asserting level actively. Stronger than a module's 10k,
         * and the only safe idle for a bare transistor whose base would
         * otherwise float. */
        gpio_put(ROSCO_RESET_PIN, idle_level());
        gpio_set_dir(ROSCO_RESET_PIN, GPIO_OUT);
        return;
    }
    gpio_set_dir(ROSCO_RESET_PIN, GPIO_IN);
    gpio_disable_pulls(ROSCO_RESET_PIN);
}

bool rosco_reset_set_mode(bool assert_high, bool idle_drive) {
    if (assert_high && !idle_drive) {
        return false;   /* a floating base holds reset; never allow it */
    }
    mode_assert_high = assert_high;
    mode_idle_drive  = idle_drive;
    release();          /* apply immediately, so the host is freed if it fixes it */
    printf("[RRST] mode: assert %s, idle %s\n",
           assert_high ? "HIGH" : "LOW",
           idle_drive ? (idle_level() ? "driven high" : "driven low") : "high-Z");
    return true;
}

void rosco_reset_get_mode(bool *assert_high, bool *idle_drive) {
    if (assert_high) *assert_high = mode_assert_high;
    if (idle_drive)  *idle_drive  = mode_idle_drive;
}

void rosco_reset_init(void) {
    gpio_init(ROSCO_RESET_PIN);
    /* Preset the output register to the ASSERTING level, so switching the pin to
     * an output drives the right way with no glitch through the other state. */
    gpio_put(ROSCO_RESET_PIN, asserting_level());
    /* 10.6mA flows while asserted, discharging C10 through the series resistor.
     * The default 4mA drive would sag and stretch the discharge. */
    gpio_set_drive_strength(ROSCO_RESET_PIN, GPIO_DRIVE_STRENGTH_12MA);
    release();
    printf("[RRST] rosco reset on GP%d, assert = %s, idle = high-Z, "
           "level %s, shifter %s\n",
           ROSCO_RESET_PIN, ROSCO_RESET_ACTIVE_LOW ? "LOW" : "HIGH",
           rosco_reset_pin_level() ? "high" : "LOW",
           rosco_reset_wired() ? "detected" : "NOT DETECTED");
}

/*
 * Everything the silicon knows about this pad, read straight from the
 * registers.
 *
 * The user reports rosco held in reset by the Pico's output while
 * rosco_reset_pin_level() reads HIGH. Those cannot both describe a pin that is
 * merely a released input, so the pad's own configuration is the thing to look
 * at rather than another inference: output enable, the output value behind it,
 * which pull is engaged, and the function select — a pad still assigned to a
 * peripheral would ignore the SIO settings entirely.
 */
void rosco_reset_pad_state(uint32_t *out) {
    const uint pin = ROSCO_RESET_PIN;
    out[0] = (sio_hw->gpio_oe  >> pin) & 1u;   /* output enable            */
    out[1] = (sio_hw->gpio_out >> pin) & 1u;   /* value it would drive     */
    uint32_t pad = padsbank0_hw->io[pin];
    out[2] = (pad >> 3) & 1u;                  /* PUE: pull-up engaged     */
    out[3] = (pad >> 2) & 1u;                  /* PDE: pull-down engaged   */
    out[4] = (pad >> 6) & 1u;                  /* IE: input enabled        */
    out[5] = (pad >> 7) & 1u;                  /* OD: output disabled      */
    out[6] = iobank0_hw->io[pin].ctrl & 0x1Fu; /* FUNCSEL, 5 = SIO         */
    out[7] = gpio_get(pin);                    /* level as the pad sees it */
}

bool rosco_reset_pin_level(void) {
    /* The pin already idles as an input with pulls disabled, so this is a read
     * and nothing more. */
    return gpio_get(ROSCO_RESET_PIN);
}

bool rosco_reset_wired(void) {
    if (mode_idle_drive) {
        /* The pin is driving its idle level; pulling against itself would say
         * nothing, and letting go could assert reset. */
        return true;
    }
    gpio_set_dir(ROSCO_RESET_PIN, GPIO_IN);
    gpio_pull_down(ROSCO_RESET_PIN);
    sleep_us(200);                      /* 50k into a short wire settles fast */
    bool held_high = gpio_get(ROSCO_RESET_PIN);
    gpio_disable_pulls(ROSCO_RESET_PIN);
    release();
    return held_high;
}

bool rosco_reset_pulse(uint32_t hold_ms) {
    if (!rosco_reset_wired()) {
        printf("[RRST] no level shifter on GP%d; refusing to pulse\n",
               ROSCO_RESET_PIN);
        return false;
    }
    if (hold_ms == 0) {
        hold_ms = ROSCO_RESET_MS;
    }
    if (hold_ms < ROSCO_RESET_MS) {
        hold_ms = ROSCO_RESET_MS;   /* shorter than ~64ms does nothing at all */
    }
    if (hold_ms > 2000) {
        hold_ms = 2000;      /* nothing here needs longer, and a stuck reset is
                              * indistinguishable from a dead board */
    }

    printf("[RRST] asserting rosco reset for %lums\n", (unsigned long)hold_ms);

    gpio_put(ROSCO_RESET_PIN, asserting_level());
    gpio_set_dir(ROSCO_RESET_PIN, GPIO_OUT);   /* switch on -> node pulled low */
    sleep_ms(hold_ms);
    release();

    reset_count++;
    printf("[RRST] released; rosco should be booting\n");
    return true;
}

uint32_t rosco_reset_count(void) {
    return reset_count;
}
