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
 * Even so, the Pico should not be wired straight to the reset node. Something
 * external does the switching, so only its drain/collector is exposed to 5V and
 * the Pico pin never is. Two arrangements, selected by ROSCO_RESET_ACTIVE_LOW:
 *
 *  ACTIVE LOW (default) — a BSS138-style bidirectional level-shifter channel.
 *    Pico -> low side (LV1), high side (HV1) -> A SERIES RESISTOR -> the node.
 *    The channel is already an open-drain translator: driving LV1 low turns the
 *    MOSFET on and pulls HV1 low; leaving LV1 high-Z lets the module's 10k
 *    pull-up hold the gate off. Fail-safe, because an unpowered Pico means
 *    VCCA = 0, gate off, reset released.
 *
 *    THE SERIES RESISTOR IS NOT OPTIONAL. See below.
 *
 *  ACTIVE HIGH — a bare N-MOSFET or NPN with its gate/base on the Pico pin,
 *    drain/collector on the reset node, source/emitter to ground. Needs a
 *    gate-to-source pulldown so an unpowered Pico cannot hold reset asserted.
 *
 * Getting this backwards holds the host in permanent reset, which looks exactly
 * like a dead board, so the polarity is explicit rather than assumed.
 */

/* 1 = drive the pin LOW to assert (level-shifter channel, the default).
 * 0 = drive the pin HIGH to assert (bare transistor with an active-high gate). */
#ifndef ROSCO_RESET_ACTIVE_LOW
#define ROSCO_RESET_ACTIVE_LOW 1
#endif

#ifndef ROSCO_RESET_H
#define ROSCO_RESET_H

#include <stdbool.h>
#include <stdint.h>

/* Drives the gate/base of an external switch, not rosco's reset node directly. */
#ifndef ROSCO_RESET_PIN
#define ROSCO_RESET_PIN 22
#endif

/*
 * WHAT THIS PIN IS ACTUALLY CONNECTED TO, on rosco r1.23 — and why it needs a
 * resistor rather than just a wire.
 *
 * The obvious tap, the RESET net on J3 pin 36, is the wrong one twice over. A
 * 68000 full reset needs RESET and HALT asserted together and HALT is not on
 * J3, so pulling RESET alone resets the MFP and glue logic but not the CPU. That
 * net also carries the CPU's own output from a RESET instruction, which a
 * pull-down would fight mid-program.
 *
 * The right tap is the reset button's timing node: S1 pin 1, equivalently 555
 * pin 2/6, held at 5V by R11 (2k2) with C10 (100uF) to ground. A 555 stretches
 * the pulse and drives a 74LS01 that pulls RESET and HALT low together, which is
 * what the button does.
 *
 * That node is an RC timing node, not a logic line, and this is the trap: in a
 * BSS138 module the discharge current flows HV -> FET -> LV -> INTO THIS GPIO.
 * 100uF charged to 5V through a bare wire is amps for an instant, far outside
 * RP2040 pad limits. rosco's own button survives it because it has R12 (270R)
 * in series.
 *
 * So ~470R goes between HV1 and S1 pin 1:
 *
 *   peak sink          5V / 470R  = 10.6mA        (hence 12mA drive strength)
 *   node held at       5 * 470/(470+2200) = 0.88V (555 triggers below 1.67V)
 *   reaches trigger    1.65 * (470||2200) * 100uF = 64ms
 *   recharge after     ~163ms, which the 555 stretches on its own
 *
 * Credit to the rosco_m68k session for the netlist reading; the numbers above
 * were recomputed independently and agree.
 */
#ifndef ROSCO_RESET_SERIES_OHMS
#define ROSCO_RESET_SERIES_OHMS 470
#endif

/* Must exceed the 64ms it takes the timing node to fall below the 555 trigger,
 * with margin for tolerance on C10 and the resistors. */
#ifndef ROSCO_RESET_MS
#define ROSCO_RESET_MS 250
#endif

void rosco_reset_init(void);

/*
 * Runtime polarity and idle behaviour.
 *
 * Which of these is right depends on the switching hardware, which cannot be
 * inspected from here, and getting it wrong holds the host in permanent reset —
 * indistinguishable from a dead board. Observed on this bench: with a module
 * whose channel was assumed to be a non-inverting open-drain translator, the
 * Pico's pin measured released (see GET /reset/state: no output enable, no
 * pulls, reading high) and the host was still held in reset. Disconnecting the
 * high side freed it and reconnecting it asserted reset again.
 *
 * So the combination is settable instead of compiled in, and the four cases are:
 *
 *   assert_high=0 idle_drive=0  open-drain translator, idle high-Z. The original
 *                               assumption. A channel that leaks, or one that
 *                               inverts, holds reset here.
 *   assert_high=0 idle_drive=1  same polarity, but the non-asserting level is
 *                               driven rather than left to the module's 10k.
 *                               Beats a leaky channel.
 *   assert_high=1 idle_drive=1  a bare NPN or N-FET with its base/gate on this
 *                               pin, or an INVERTING channel. Driving the idle
 *                               level low is required, not optional: a floating
 *                               base turns partly on and holds reset.
 *   assert_high=1 idle_drive=0  a floating base. Never useful; rejected.
 *
 * Driving the idle level is safe in every arrangement this pin is documented for,
 * because the pin always faces a gate, a base or a shifter's low side through a
 * resistor — never the 5V reset node itself.
 */
bool rosco_reset_set_mode(bool assert_high, bool idle_drive);
void rosco_reset_get_mode(bool *assert_high, bool *idle_drive);

/*
 * Raw level on the pin, with no pulls and no probing — a pure read that cannot
 * disturb anything. High is the idle state (the module's 10k holds it there);
 * low means we are asserting reset, or something else is holding it.
 */
bool rosco_reset_pin_level(void);

/* Fills 8 words: oe, out, pull-up, pull-down, input-enable, output-disable,
 * funcsel, level. Purely a register read. */
void rosco_reset_pad_state(uint32_t *out);

/*
 * Is the level-shifter channel actually attached?
 *
 * PERTURBS THE LINE. It engages the internal pull-down for 200us, which shifts
 * the level-shifter's low side, so it must NOT be called from routine polling.
 * It was wired into /status, which this session polls every few seconds, and
 * rosco ended up held in reset until the user unplugged the wire. A check on a
 * reset line has to be on request only — see R22.
 *
 * The module's 10k pull-up to 3.3V on LV1 beats the RP2040's ~50k internal
 * pull-down, so the pin still reads high with the pull-down engaged. An
 * unconnected pin does not. Worth distinguishing, because /rosco/reset used to
 * answer ok:true while pulsing a pin wired to nothing — and a reset that
 * silently does not happen is read as "the host ignored it".
 */
bool rosco_reset_wired(void);

/*
 * Assert for hold_ms (0 = ROSCO_RESET_MS), then release. Returns false without
 * touching the pin if nothing is attached.
 *
 * Blocking; it runs on core0 from the web handler and core1 keeps serving
 * throughout, which matters because rosco starts probing the card within about a
 * second of coming out of reset. The hold is well inside the watchdog's window,
 * which core0 stops petting for the duration.
 */
bool rosco_reset_pulse(uint32_t hold_ms);

/* Number of resets issued, for the status page. */
uint32_t rosco_reset_count(void);

#endif /* ROSCO_RESET_H */
