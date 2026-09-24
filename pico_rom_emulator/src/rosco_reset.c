#include "rosco_reset.h"

#include <stdio.h>

#include "pico/stdlib.h"
#include "hardware/gpio.h"

static uint32_t reset_count = 0;

/* Idle state: input, no pull. The external switch's own gate pulldown holds it
 * off, so rosco is never held in reset because the Pico is unpowered or
 * rebooting — which would be a spectacular way to make this worse. */
static void release(void) {
    gpio_set_dir(ROSCO_RESET_PIN, GPIO_IN);
    gpio_disable_pulls(ROSCO_RESET_PIN);
}

void rosco_reset_init(void) {
    gpio_init(ROSCO_RESET_PIN);
    gpio_put(ROSCO_RESET_PIN, 0);
    release();
    printf("[RRST] rosco reset available on GP%d (open-drain via external "
           "switch)\n", ROSCO_RESET_PIN);
}

void rosco_reset_pulse(uint32_t hold_ms) {
    if (hold_ms == 0) {
        hold_ms = ROSCO_RESET_MS;
    }
    if (hold_ms > 2000) {
        hold_ms = 2000;      /* nothing here needs longer, and a stuck reset is
                              * indistinguishable from a dead board */
    }

    printf("[RRST] asserting rosco reset for %lums\n", (unsigned long)hold_ms);

    gpio_put(ROSCO_RESET_PIN, 1);          /* switch on -> reset node pulled low */
    gpio_set_dir(ROSCO_RESET_PIN, GPIO_OUT);
    sleep_ms(hold_ms);
    release();

    reset_count++;
    printf("[RRST] released; rosco should be booting\n");
}

uint32_t rosco_reset_count(void) {
    return reset_count;
}
