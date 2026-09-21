# Research: Pico as an SD card on rosco_m68k r1.23

**Branch**: `006-rosco-sd-emulator`, taken from `001-pico-rom-emulator` (`f1e70b1`) to inherit
the Pico-side FatFs/SD layer and the WiFi web UI.
**Target**: rosco_m68k **r1.23**, MC68901 MFP, SD on the dedicated **J4** connector.
**Date**: 2026-09-20

The Pico plugs in where the Arduino SD adapter goes and **pretends to be the card**. Rosco's
firmware — `bbsd.c` over `mfp_gpio_spi.h` — is not modified, not recompiled, and never knows.

Facts below are read out of rosco's sources on `develop`, not recalled.

> **Board variant matters.** rosco 2.x uses the XR68C681 DUART (`dua_gpio_spi.h`,
> `dua_spi_asm.asm`); r1.x uses the MC68901 MFP (`mfp_gpio_spi.h`). The two differ in pin map,
> signal polarity **and clock idle level**. Everything here is the **MFP** path. See R8 for the
> DUART differences, which matter only if this is ever ported to a 2.x board.

---

## R1: Rosco bit-bangs SPI on the MFP's GPDR register

There is no SPI peripheral. `mfp_gpio_spi.h` is inline 68k assembly writing the MFP's single
GPIO data register one bit at a time. Two consequences shape the design:

- **SCK is slow and irregular.** Each edge is a 68k bus access (8-12 cycles, ~1-1.5 µs at
  8 MHz), and edges are separated by whatever the instruction stream does — including an
  interrupt landing mid-byte. The emulator must be driven purely by **edges** and tolerate
  unbounded gaps. It must never frame a byte using a timeout or a delay.
- **Nothing is fast.** Effective rate is well under 500 kHz. The Pico has enormous slack;
  correctness is the only difficulty here, never throughput.

## R2: Pin map — MFP GPDR bits (from `mfp_gpio.h` + `mfp_gpio_spi.h`)

| GPDR bit | Name | SPI role | Header pin |
|---|---|---|---|
| 0 | `led_green` | — (active low) | — |
| 1 | `led_red` | — (active low) | — |
| 2 | `GPIO1` | **CS** | J5 pin 1 |
| 3 | `GPIO2` | **SCK** | J5 pin 3 |
| 4 | `GPIO3` | **COPI** (MOSI) | J5 pin 5 |
| 5 | `GPIO4` | **CIPO** (MISO) | J5 pin 7 |
| 6 | `GPIO5` | **CS1** (2nd device) | J5 pin 9 |
| 7 | `UART_CTS` | — | JP1 |

**The SPI signals are direct sense, not inverted.** Only the two LEDs are active low. (The
DUART variant inverts everything — see R8 — so don't carry that assumption over.)

CIPO is *read back from GPDR*, the same register the outputs are written to; the MFP's DDR
selects direction per bit.

**J4 (r1.23) is the standard 6-pin SD pinout** — CS, SCK, MOSI, MISO, VCC, GND — confirmed by
the user against the board. It carries the MFP signals above on the same pinout any Arduino SD
adapter uses, which is what makes the Pico a drop-in replacement for that adapter. The firmware
source only documents the J5 mapping (GPIO1-5 on pins 1/3/5/7/9), so J4 is not derivable from
it; this is a board fact, not a code fact.

Do **not** connect VCC. rosco's 5V supply has no business on the Pico, which is powered over
USB; only the four signals and a common ground cross between them, with R7's shifters on the
three rosco-driven ones.

## R3: Clock and edges — plain SPI mode 0, SCK idles LOW

The header says "SPI mode 0 (CPOL=0, CPHA=0)" and, unlike its DUART sibling, the code agrees.

From `spi_read_byte`, per bit:
```
move.b sck_lo,(gpdr)    ; SCK LOW
move.b sck_hi,(gpdr)    ; SCK HIGH   <- rising edge
btst.b cipobit,(gpdr)   ; sample CIPO, after the rising edge
```
From `spi_send_byte`, per bit: COPI is written together with SCK low, then SCK is set high — so
COPI is stable across the rising edge.

So rosco samples on the **rising** edge and changes data on the **falling** edge. Textbook
mode 0 in both directions. The emulator is therefore an ordinary mode-0 slave: **sample MOSI on
the rising edge, drive MISO on the falling edge.**

The only non-textbook part is framing: SCK idles low with unbounded gaps between bytes and
between bits, so the state machine must key on edges alone and never on the idle level or on
elapsed time.

## R4: `spi_read_byte` does NOT send 0xFF — it doesn't drive COPI at all

The comment says "sends one dummy 0xff byte". The code does not: `spi_read_byte` and
`spi_read_buffer` only toggle SCK and sample CIPO. COPI is left at whatever level the last
transmitted bit left it, static for the whole read.

**Consequence: the emulator must never use incoming 0xFF fill bytes as a signal.** A
conventional card emulator often waits for 0xFF polling bytes to decide when to speak. Here
there are none. Everything must be driven by counting clocks after a recognised command. This
is the single most likely way a textbook implementation silently fails on this board.

## R5: Command set to implement (from `bbsd.h` / `bbsd.c`)

Init: CMD0 → CMD8 → ACMD41 (up to `BBSD_MAX_ACMD41_RETRIES` = 400) → CMD58, with card typing
across `BBSD_CARD_TYPE_V1` / `V2` / `SDHC`. Then:

- **CMD17** single block read — the workhorse
- **CMD9** CSD, via `BBSD_readreg`, behind `SD_SIZE_SUPPORT`
- R1: `0x00` ready, `0x01` idle, `0x04` illegal command; `BLOCK_START` = `0xFE`

**Report SDHC.** Block addressing is then in blocks rather than bytes, removing every
byte/block conversion in the emulator.

`BBSD_read_data(block, start_ofs, count)` issues CMD17 and then reads only *part* of the
512-byte block before dropping CS. The emulator must accept CS going high mid-block and reset
cleanly, carrying no half-finished state into the next command. Whether rosco takes this path
at all depends on `SD_BLOCK_READ_ONLY` in the installed firmware (unconfirmed) **and** on
`can_partial_read`, which rosco derives from the CSD — so what we report in CMD9 partly decides
it. Supporting mid-block CS deassert is cheap; do it regardless.

## R6: Timeouts are loop counts, not time — in our favour

`bbsd.h` states the timing constants are "measured in 'nops' ... tuned based on your CPU speed".
`BBSD_COMMAND_RESPONSE_RETRIES` = 400 gives the emulator 400 polled bytes to produce an R1 —
milliseconds of budget. There is no *minimum* latency either, so answering instantly is safe.

## R7: Scope decision — read-only to rosco, writes over WiFi

Confirmed with the user: **rosco never writes.** CMD24/CMD25, the data-response token, and
card-busy signalling are all out of scope. Writes reach the image over WiFi, through the web UI
inherited from 001.

This removes most of the risk from the emulator, but introduces one problem worth naming now:
**rosco caches FAT structures.** If the WiFi side rewrites the image while rosco has the volume
mounted, rosco is reading a filesystem that changed underneath it. There is no card-detect line
on this interface to signal removal. Options, cheapest first:

1. **Updates take effect on rosco's next mount** — swap the image only at a quiescent point
   (no CS activity for N seconds), tell the user to reset rosco. Honest and trivial.
2. **Atomic snapshot swap** — keep serving the old image to any in-flight session, swap the
   pointer when idle. Same as 1 but never serves a torn image mid-read.
3. Emulate removal by failing commands to force re-init — depends on rosco's FAT layer actually
   re-initialising, which is unverified and probably not worth it.

Recommend 2. It is barely more work than 1 and eliminates the torn-read case entirely.

## R8: DUART (rosco 2.x) differences, for future reference

Not applicable to r1.23, recorded so the assumption is never carried over by accident:

- Pins live on the DUART output/input ports: CS = out 2, SCK = out 4, COPI = out 6,
  CIPO = **in** 2, CS1 = out 7.
- **GPIO is active low** — a write to `W_OPR_SETCMD` drives the pin *low*.
- **SCK idles HIGH**, and rosco samples CIPO *while SCK is low*, ~1 µs after the falling edge
  (still inside a normal card's valid window, so a mode-0 slave still works — but the idle
  level differs, which matters for any edge-counting state machine).
- `dua_gpio_spi.h`'s C fallback is **broken**: `spi_exchange_byte` ORs received bits into its
  outgoing argument and returns a variable never assigned. Dead in practice
  (`USE_ASM_DUART_SPI` is 1), but useless as a reference. Its asm `spi_exchange_byte` sits
  behind `ifd WIP_UNTESTED_CODE`. The MFP path has no such problem.

## R9: Rosco and RetroKernel share `fat_io_lib`

Rosco's `code/software/libs/src/sdfat/fat_io_lib/` is the same library RetroKernel uses. Not
needed by the emulator, which works at the block layer below any filesystem — but it means an
image built on either side is readable by the other, and a FAT quirk found in one applies to
the other.

---

## Design implications

- **PIO, not the SSP peripheral.** The RP2040's hardware SPI can do slave mode, and at these
  speeds the CPU has microseconds per byte to spare, but SD needs byte-level control of when
  MISO turns around and clean CS framing. PIO gives explicit per-edge control and hands bytes
  over FIFOs. SSP stays as a fallback if PIO proves awkward.
- **Two PIO programs or one**: an edge-driven shift-in on the rising edge and shift-out on the
  falling edge, with CS deassert resetting the state machine — per R3 and R4, entirely
  clock-driven with no timing assumptions.
- **Test without rosco first.** A second Pico driving the same bit-banged pattern (the 68k
  sequence in R3 is trivial to reproduce, including the irregular gaps and the *absence* of
  0xFF fill from R4) exercises everything before the real board is in the loop.

## Still open

1. **`SD_BLOCK_READ_ONLY` in the installed firmware** — decides whether the partial-read path
   is live. Supported regardless, and the CSD reports `READ_BL_PARTIAL = 0` so rosco prefers
   the whole-block path anyway; this only affects test priority. (R5)

## Settled

- **J4 pinout** — standard 6-pin SD. (R2)
- **Image update policy** — R7 option 2, atomic snapshot swap, implemented in `sd_image.c`.
  Guarantees no torn read; does **not** give rosco a coherent filesystem across a swap, since
  rosco caches FAT structures and there is no card-detect line to announce a change. A reset is
  still required for a new image to be meaningfully visible.
- **Pico SDK version** — staying on 2.0.0 (the VS Code extension's install at `~/.pico-sdk`).
  Nothing in use needs a newer one; the PIO API, cyw43 and lwIP are stable across 2.x. The
  reason to revisit would be moving to an RP2350/Pico 2, which would be worth doing before
  board bring-up rather than after. `build.sh` pins the version in one place.
