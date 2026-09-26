#include "rosco_reset.h"

#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/gpio.h"

static uint32_t reset_count = 0;

/* Idle state: high-impedance input.
 *
 * For the active-low level-shifter wiring, the module's own 10k pull-up to 3.3V
 * then holds the channel off. For the active-high transistor wiring, its gate
 * pulldown does. Either way rosco is never held in reset because the Pico is
 * unpowered or rebooting, which would be a spectacular way to make this worse. */
static void release(void) {
    gpio_set_dir(ROSCO_RESET_PIN, GPIO_IN);
    gpio_disable_pulls(ROSCO_RESET_PIN);
}

void rosco_reset_init(void) {
    gpio_init(ROSCO_RESET_PIN);
    /* Preset the output register to the ASSERTING level, so switching the pin to
     * an output drives the right way with no glitch through the other state. */
    gpio_put(ROSCO_RESET_PIN, ROSCO_RESET_ACTIVE_LOW ? 0 : 1);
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

bool rosco_reset_pin_level(void) {
    /* The pin already idles as an input with pulls disabled, so this is a read
     * and nothing more. */
    return gpio_get(ROSCO_RESET_PIN);
}

bool rosco_reset_wired(void) {
    gpio_set_dir(ROSCO_RESET_PIN, GPIO_IN);
    gpio_pull_down(ROSCO_RESET_PIN);
    sleep_us(200);                      /* 50k into a short wire settles fast */
    bool held_high = gpio_get(ROSCO_RESET_PIN);
    gpio_disable_pulls(ROSCO_RESET_PIN);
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

    gpio_put(ROSCO_RESET_PIN, ROSCO_RESET_ACTIVE_LOW ? 0 : 1);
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
