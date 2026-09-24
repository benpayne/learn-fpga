/*
 * rosco_reset.h — pulse rosco's reset line from the Pico.
 *
 * Every debug cycle needed a human to press rosco's reset button. This lets the
 * Pico do it, so a test is: zero the counters, reset the host, read the counters.
 *
 * ELECTRICAL CONTRACT — this pin is OPEN-DRAIN, never push-pull.
 *
 * rosco's own reset circuitry drives that node. Driving it high from a 3.3V
 * push-pull output would fight it, and the node sits at 5V when idle, which the
 * RP2040's non-5V-tolerant GPIO must never see. So the pin is only ever an
 * output driving LOW, and is returned to a high-impedance input the rest of the
 * time.
 *
 * Even so, the Pico should not be wired straight to the reset node. Use an
 * N-channel MOSFET or NPN transistor as the switch, so only its drain/collector
 * is exposed to 5V and the Pico pin never is. See the wiring note in the
 * project docs.
 */

#ifndef ROSCO_RESET_H
#define ROSCO_RESET_H

#include <stdbool.h>
#include <stdint.h>

/* Drives the gate/base of an external switch, not rosco's reset node directly. */
#ifndef ROSCO_RESET_PIN
#define ROSCO_RESET_PIN 22
#endif

/* Long enough for any reset supervisor to latch; rosco's own button press is
 * far longer than this. */
#ifndef ROSCO_RESET_MS
#define ROSCO_RESET_MS 150
#endif

void rosco_reset_init(void);

/* Assert for hold_ms (0 = ROSCO_RESET_MS), then release. Blocking; it runs on
 * core0 from the web handler and core1 keeps serving throughout, which matters
 * because rosco starts probing the card within about a second of coming out of
 * reset. */
void rosco_reset_pulse(uint32_t hold_ms);

/* Number of resets issued, for the status page. */
uint32_t rosco_reset_count(void);

#endif /* ROSCO_RESET_H */
