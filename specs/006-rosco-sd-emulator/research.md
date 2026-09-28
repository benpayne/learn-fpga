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

---

## R10: First hardware bring-up on rosco r1.23 (2026-09-24)

### The PIO slave works

First run with rosco connected, via a TXS0108E level shifter:

    cs=16  rx=26896  tx=148  cmds=140  blocks=0  unknown=96  last=0x3B

`cmds=140` is the result that mattered. The PIO program — never previously
tested against a real clock edge — frames bytes correctly against a bit-banged
68k. Clock polarity, bit alignment, CS framing and the shifters are all good,
and `last=0x3B` (CMD59) is the final step of `BBSD_initialize`, so rosco gets a
long way in. Both datasheet assumptions in `sd_slave.c` held: `SM_RESTART` does
not reset the PC, and `pio_sm_exec` works while the SM is disabled.

### Spurious command frames

`unknown=96` of 140. Framing is a heuristic — any byte matching `01xxxxxx`
opens a frame — so line activity manufactures commands. Answering them was the
damaging part: an illegal-command R1 went into the TX queue, injecting a junk
byte into data rosco was reading.

Fixed by answering unimplemented commands with **silence**, so a spurious frame
contributes nothing and MISO keeps reading 0xFF, which the host polls through
anyway. Also rejecting frames whose final byte has the end bit clear (every
real frame ends `CRC7 << 1 | 1`).

Notably `badend=0` on the next run, with `last_cmd=63` — a command byte of
`0x7F` followed by `0xFF` filler. That is a shifted view of an idle-high line,
not random noise, so these frames are structured rather than thermal.

### R11: The SD bus is disturbed by rosco *clocking*, not by its presence

Three boots, same wiring, only rosco's state differing:

| rosco | ACMD41 retries | CRC errors | Outcome |
|---|---|---|---|
| off | 7 | 1 on CMD0 | boots, marginal |
| on, idle | **2** | none | cleanest boot observed |
| on, clocking | — | — | DMA timeout, core1 dies |

Two things follow, and both contradicted a theory held at the time:

**5 V on `VCCB` is not harmful — it is better.** The concern that `VCCA` (3.3 V)
above an unpowered `VCCB` violates the TXS0108E's requirements was applied to
the wrong symptom. It does not cause the failure; it appears to explain the
*marginality* when rosco is off (7 retries, a CRC error), since that is the
unspecified state. Rosco powered and idle is the healthiest configuration.

**The failure is rosco actively switching.** `VCCA` is the Pico's 3V3 rail,
which is also its GPIO supply, so the shifter's one-shot drivers spiking current
on ~215k edges sag the rail or move the ground reference, and SPI1 to the SD
card loses margin until a DMA transfer times out.

This is not merely a boot-order problem, which is how it was first filed.
During a real block read rosco asserts CS, sends CMD17, then **polls
continuously while the Pico reads the SD card** — so the Pico's SD access
happens precisely while rosco clocks. The failing condition recurs on every
block, at runtime.

Remedies, in order of preference:

1. Decoupling at the shifter: 100 nF at `VCCA`–GND against the pins, 10 uF
   bulk, 100 nF at `VCCB`–GND.
2. A second short, thick ground wire between rosco and the Pico. One thin
   breadboard jumper is a shared impedance carrying rosco's SPI return current.
3. **Resistor dividers instead of the shifter** on the three rosco->Pico lines
   (1k series, 2k to ground, giving 3.33 V), with MISO direct. Passive, so they
   draw nothing from the Pico's 3V3 and remove the noise mechanism rather than
   decoupling it. Thevenin ~667 ohm against ~1 us edges is irrelevant.

A non-LV buffer (HC/HCT/AHC/LS) cannot substitute: those are not 5 V tolerant
when powered at 3.3 V, and powering them at 5 V puts 5 V on the Pico's inputs.
5 V tolerance at 3.3 V VCC is exactly what the LVC family provides.

### R12: One SD timeout used to cost a physical replug

`spi_transfer()` returned false cleanly on timeout, but `sd_spi_write()` did
`myASSERT(success)` and panicked core1. Core0 then skipped `web_server_init()`
and called `web_server_poll()` -> `cyw43_arch_poll()` on an uninitialised
stack, faulting too. With both cores dead USB went unserviced, so even the
1200-baud BOOTSEL touch was unavailable.

Both ends fixed (either alone would have kept the board reachable): the SD write
returns `SPI_FILL_CHAR` and reports instead of asserting, and `web_server_poll()`
returns early until cyw43 has actually initialised.

Related: `stty -F /dev/ttyACM0 1200` reboots the board into BOOTSEL —
`PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE` defaults to 1 in SDK 2.0.0. No root,
unlike `picotool reboot -f -u`. Wrapped in `flash.sh`.

---

## R13: WORKING — rosco boots from the emulated card (2026-09-24)

    Searching for boot media... SDHC card; Loading.......
    Loaded 31228 bytes in ~2 sec.
    rosco_m68k [FW:6B.00]: SD Card Menu - (c) 2020 Xark, MIT License
    Dir: /     <Mem 1024K  Uptime 00:04>
    Press A-U to run, 0-0 for dir, RETURN for prompt, SPACE to reload:

rosco r1.23 initialises the Pico as an SDHC card, mounts the FAT16 image, loads
ROSCODE1.BIN (31228 bytes, 61 sectors) and runs it. All 22 files and the DWIN_SET
directory list with correct sizes. 116 block reads, zero read errors, zero
misframes, every transaction complete.

### The fixes, in the order they were needed

| Fix | Symptom it removed |
|---|---|
| Decoupling caps + resistor dividers instead of the TXS0108E | Pico browning out whenever rosco was reset |
| MISO parked high across CS-high, tri-stated when the host is absent | `wait_for_card()` never saw 0xFF, so every command but CMD0 was silently withheld |
| Wait for SCK low before enabling the SM | Byte framing one bit early; CMD0 decoded as CMD10 |
| Assemble the whole CMD17 response atomically | Host skipped the 0xFE token as "busy" and took a data byte as R1 |
| No printf while CS is asserted | Telemetry stalling the core1 loop mid-payload |
| `push noblock` instead of autopush on RX | A full receive FIFO stalling the state machine, freezing both directions |
| DMA-driven response | Payload depending on core1 being scheduled for ~514 byte-times |
| CMD10 removed | A misframed CMD17 answered with a CID block the host accepted as a sector |

### What this cost, and what it teaches

Three bugs had the same shape: the emulator produced correct bytes but was wrong
about WHEN they became visible. The host's two-phase polling makes that part of
the protocol contract — `0xFE` is ambiguous between "busy" (bit 7 set) and "data
token", so R1 and token ordering is load-bearing, and `BBSD_read_block` checks no
CRC, so a late byte is accepted as data rather than rejected.

The host-side test harness models the wire faithfully and still missed all three,
because it had no FIFO and no notion of latency. A protocol model without timing
cannot catch timing bugs; the counters on real hardware are what found them.

Four diagnoses of mine were confidently wrong and worth recording as a pattern:

- **CMD10 was a phantom.** Four frames decoding as index 10 looked like intent; it
  appears nowhere in rosco's driver. Implementing it then suppressed the very
  evidence needed later, because those frames stopped being logged as unknown —
  and worse, it created a silent-corruption path.
- **`badend: 0` read as reassurance.** The end-bit check passed on all 100
  corrupted frames because the shift produced `0xFF` as the final byte. A check
  that cannot fail on the bug at hand is not evidence.
- **"Undercounting" dismissed a real truncation.** Arithmetic on the transmit total
  disproved it in one step.
- **`VCCA > VCCB` blamed for the brownouts.** It correlated with the marginality,
  not the failure; rosco powered and idle was the cleanest boot of the three.

Each correction came from the other agent reasoning over driver source or
arithmetic rather than from instrumentation. The instrumentation made the
corrections *checkable*, which is a different and lesser thing than finding them.

### Still open

- **No retry anywhere in the host.** `BBSD_read_block` makes one attempt and
  `fl_fread` breaks on failure, so any single bad read is fatal. Reliability has to
  be structural, which is what the DMA path now provides.
- **Byte alignment still depends on restarting the SM before the host's first
  clock.** The SCK-low guard makes that safe rather than guaranteed. Resynchronising
  in PIO on the CS edge would remove CPU latency from the path entirely.
- **Reset automation** (`POST /rosco/reset`) is implemented but unwired; the
  switching part is outstanding.
- **Next test:** running a program from the menu, which exercises reads through
  rosco's SD *library* rather than the firmware loader.

## R14: Complete — programs run from the menu too (2026-09-24)

ehbasic.bin loads and runs from rosco's SD card menu. Counters for a session
covering a kernel boot, the menu, and several program loads:

    cmds: 354   blocks: 312   unknown: 0   badend: 0   rderr: 0
    hist: CMD0:7 CMD8:7 CMD55:7 CMD41:7 CMD58:7 CMD59:7 CMD17:312
    txns: 532/1 x8   (every transaction complete)
    lbas: 4029..4052 (sequential data-region reads)

Both host code paths now work: the firmware loader in stage2, and rosco's SD
library that user programs use. The library path was the harder one, because a
user program's timing is far less regular than the loader's tight clocking loop.

### The last bug: alignment had to leave the CPU entirely

Running a program failed with "*** Read error at offset 1024" while booting
worked, and the counters named it: CMD10:20 out of 327 commands. Those are
misframes — the one-bit-early shift that reads 0x40 as 0x4A — each one a failed
read, against a host with no retry.

The cause was that the state machine was stopped and restarted by the CPU on each
CS edge. The SCK-low guard prevents starting mid-BIT but not mid-BYTE: begin three
bits into the host's first byte and every boundary is three bits out for the whole
transaction, replies included. The loader clocks predictably so the CPU was
usually fast enough; a user program has interrupts and other work, so it was not.

**Two failed attempts before the right one, both worth recording.** Moving CS to a
GPIO interrupt hung the board twice, needing a physical BOOTSEL replug each time:

- `gpio_set_irq_enabled_with_callback()` installs a BANK-WIDE callback and the
  cyw43 driver uses GPIO interrupts too. They collide, and the handler can run on
  core0 inside the network stack while core1 is in the same code — which a
  single-core flag guard cannot protect against.
- The handler also inherited `bus_acquire()`'s ~0.8ms spin waiting for SCK low.
  In interrupt context that starves the SD card's own DMA completion interrupt,
  which appeared instantly as "Notification wait timed out in spi_transfer".

After the first hang I patched the spin and shipped again without reconsidering
the approach. That was the error: a hang is evidence the approach is wrong, not a
bug to patch.

The fix is to let the state machine wait on CS itself:

    restart:
        jmp pin, restart    ; spin while CS is high
        wait 0 pin 1        ; begin only once SCK is low
        ... 8 bits ...
        push noblock
        jmp pin, restart    ; re-check at every byte boundary

One instruction of latency, about 8ns, and the CPU is out of the path by
construction. The machine now runs continuously rather than being stopped and
started per transaction; the CPU only keeps bookkeeping in step, which no longer
has to be timely because alignment does not depend on it.

### Residual, documented rather than hidden

If CS is released while the program is blocked in `wait 1 pin 1` mid-byte, it
stays blocked until the next transaction's first clock and finishes the stale byte
with new bits. In practice the host completes whole bytes before releasing CS, so
the program sits at a byte boundary where `jmp pin` catches it. An aborted
mid-byte transaction would misalign once and self-correct at the next
`reset_card()`, which clocks with CS high.

Still outstanding: the reset transistor is unwired, so `POST /rosco/reset` pulses
nothing and every test needs a human. That is the main remaining drag.

## R15: Correction to R3 — the MFP leaves SCK HIGH, not low (2026-09-24)

R3 states that on the MFP path SCK idles low. That is wrong, and it was told to
the rosco-side agent as well.

Reading `GET /pins` with rosco powered and idle returns `sck: 1`. Looking again at
`mfp_gpio_spi.h`, both `spi_send_byte` and `spi_read_byte` end every bit with "set
SCK high", so the line sits HIGH between bits, between bytes and between
transactions.

The emulator is unaffected, by luck rather than design: after `jmp pin` sees chip
select asserted the program does `wait 0 pin 1`, which waits for SCK to fall. From
an idle-high line that is the first falling edge of the first bit, which is
exactly the right place to start. Had the program assumed idle-low and waited for a
rising edge instead, it would have started half a bit late on every transaction.

Worth recording because the mistake was invisible: the code was right, the mental
model was wrong, and nothing failed to reveal it.

## R16: A failure that is not ours — Xosera and the MC68901 (2026-09-24)

With the Xosera graphics card refitted, rosco stopped initialising the card:
CMD0:302 across roughly three boots, `txns` of 2140/20 repeated — `send_idle()`
retrying its 20 CMD0s, five times per boot.

Evidence that the SPI side is healthy:

- command frames arrive byte-perfect: `40.00.00.00.00.95`
- we transmit `01` (R1 idle) in reply, confirmed in the transmit log
- `GET /pins` with the bus idle: `cs:1 sck:1 mosi:1 miso:1 miso_contended:false`
- the contention check parks MISO high and reads it back high, so nothing on the
  host side is driving that line — a corrupted MFP direction register making MISO
  an output is ruled out
- that also clears the 330R series resistor added at the same time: it drives high
  fine at DC, and 330R into even 100pF is a 33ns time constant against ~1us bit
  times

Evidence that the host is unwell independently of SPI: rosco's own serial console
output is corrupted with Xosera fitted, dropping characters mid-banner, which it
did not do before.

The UART and the GPIO data register holding MISO are both on the MC68901. If its
register accesses are unreliable with Xosera present, reads of GPDR return garbage
— precisely "never sees a clean 0x01" — and UART writes are damaged too. One
cause, both symptoms, neither on the SPI wire.

Recorded because it is the first failure in this feature that instrumentation
exonerated rather than convicted us. The useful discriminator, suggested to the
other agent: with Xosera fitted, is the console clean when the SD card is not
touched at all? If so the SD path is a bystander.

Added `GET /pins` for this: instantaneous pad levels plus the MISO contention
check, which only runs while chip select is released because it injects an
instruction into the state machine.

## R17 — a wedge that looked like a reboot, and how to tell them apart (2026-09-24)

The firmware stopped answering the network during a program load from rosco's menu, and
stayed down. The obvious readings — watchdog reset, hard fault, brownout on rosco's 5V rail
dragging the Pico with it — are all wrong, and one cheap check rules out every one of them.

**Every RP2040 reset re-enumerates USB.** So the creation time of the CDC device node is the
time of the last boot:

```
stat -c %y /dev/ttyACM0        # last enumeration = last boot
lsusb -d 2e8a:                 # device number changes on every re-enumeration
```

Here that timestamp was 11 s after the `.uf2` was built — i.e. the flash — and it did not
change again across the whole outage. The chip had not restarted. It follows that it was not a
watchdog (there was none), not a fault that reset it, and not a loss of the Pico's 3.3V rail,
because losing the rail drops the USB device.

Two further observations narrowed it to a deadlock rather than a crash:

- ARP for the Pico's address went INCOMPLETE. The WiFi link was gone, not just TCP.
- `stty -F /dev/ttyACM0 1200` did not re-enumerate it. The SDK's BOOTSEL-via-baud path runs
  from the USB interrupt, so this looked like proof that **no interrupts were being serviced**.

  **That inference was wrong — see R19.** The same test on the next occurrence re-enumerated
  immediately, so the firmware was alive both times and the outage was a WiFi dropout. Why the
  first touch did nothing is unexplained; it followed a 12 s `cat` of the port, so the line-state
  transition the SDK watches for may simply not have been generated. One negative result from a
  path with its own failure modes was not the proof it was presented as. The cross-core race
  below is a real defect and worth fixing on its own terms, but it was not established as the
  cause of this outage.

**Cause.** The `/pins` diagnostics added earlier that day called `sd_slave_probe_miso()`,
`sd_slave_measure_rise()` and the contention check in `sd_slave_read_pins()` directly from the
HTTP handler on core0. Those are not pin reads: they inject instructions into the PIO state
machine and change pad directions and pull-ups — core1's property — and the SDK helpers take
spinlocks with interrupts off. Sustained CMD17 traffic is the window that makes the collision
likely, which is when it died.

**Fix.** Core0 requests a probe, core1 performs it between transactions and publishes the
result, core0 reads it with a 500 ms bound. Same one-owner-no-locks shape as `wifi_cfg_ready`
and the image lease. Note that diagnostics have now broken the thing they were measuring
twice: once via blocking `printf` (see the comment in main.c's telemetry block) and once here.
A probe that touches the wire is not read-only.

**Guard.** A dual-core watchdog: core0 pets it only while core1's heartbeat is fresh, so
either core wedging resets within 8 s. The count and which core stalled survive in watchdog
scratch registers (magic word to distinguish a watchdog reboot from power-on junk) and appear
in `/status` as `wd_reboots` / `wd_stalled_core` — so a recurrence is a recorded number rather
than an inference from filesystem timestamps.

**Incidental result.** The MISO continuity measurement finally resolved once averaged over 256
trials: 7779 ticks to charge MISO versus 2019 on an unconnected reference pin. The wire and its
load are present, which clears the 330R series resistor and the connection end to end. The same
read showed CS/SCK/MOSI all high, i.e. rosco powered and idle; an earlier read of 0/0/0 through
the dividers had genuinely meant rosco was powered off.

## R18 — MISO idled LOW from power-up, which is why CMD0 retried 100 times (2026-09-26)

`sd_slave_init()` turned MISO into an output and never set its level. Pin direction and pin
level are separate: the pad's level comes from the PIO's output register, which is zero until
the program's first `OUT`. So from power-up until the host clocked a byte out of us, **MISO was
driven low**.

That is fatal, not untidy. `raw_sd_command_force()` gates every command except CMD0 behind
`wait_for_card()`, which needs one byte reading exactly 0xFF within 100 tries. A host that
starts polling while MISO sits low never gets it and never clocks a command. The signature is
`CMD0` repeated 100 times with nothing after it, and transactions of ~100 bytes carrying zero
commands — which is exactly what the counters showed, and what the rosco side independently
computed from its own byte arithmetic ("rosco reads MISO low").

Measured directly rather than inferred: `/pins` reported `"miso": 0` on an otherwise healthy,
idle emulator. After the fix the same field reads 1.

The fix parks the pin high with the state machine stopped, before enabling it:

```c
pio_sm_set_enabled(pio, sm, false);
pio_sm_exec(pio, sm, pio_encode_set(pio_pins, 1));
miso_drive(s, true);
pio_sm_exec(pio, sm, pio_encode_jmp(s->offset));
pio_sm_clear_fifos(pio, sm);
pio_sm_set_enabled(pio, sm, true);
```

Stopped, because `pio_sm_exec()` on a running machine that is stalled on a blocking instruction
**discards** that instruction — safe here, where nothing is in flight, and not safe on the
host-return path in `sd_slave_poll()`, which is why that one only changes the direction.

**Why this regressed.** The reasoning was already written down, in `bus_release()` — including
the exact failure mode and the 0xFF-within-100-tries detail. But `bus_release()`/`bus_acquire()`
became unreachable when chip select moved into the PIO program, and the live `sd_slave_init()`
path never had the park. The knowledge survived; the code that applied it did not. Both dead
functions are now deleted and their essential reasoning moved into `sd_slave_init()`, where it
governs the code that actually runs.

It worked before only by luck: once any byte is clocked with an empty TX FIFO the program
shifts out 0xFF and MISO stays high afterwards, so a host that had already completed one
transaction was unaffected. Every Pico reflash reintroduced it — which is why it looked like it
came and went with unrelated changes such as fitting or pulling the Xosera card.


## R19 — "the Pico crashed" was a WiFi dropout, twice (2026-09-26)

The firmware went unreachable again: no HTTP, ARP FAILED, and nine minutes without a USB
re-enumeration, so it had not rebooted. By R17's reasoning that is a wedge.

It was not. `stty -F /dev/ttyACM0 1200` re-enumerated the device immediately (104 -> 105) and it
came up in BOOTSEL, which requires a live USB interrupt and a running firmware. **The emulator
was fine the whole time and the card was still being served.** What had died was the WiFi
association.

And the watchdog added in R17 proves the same thing independently, which is why it was worth
adding: `wd_reboots` stayed 0, meaning core0 kept reaching the top of its loop and petting it
throughout. A wedged core0 would have reset the board within 8 s.

**Cause.** `web_server_poll()` was one call to `cyw43_arch_poll()`. cyw43 does not re-associate
by itself, so once the access point dropped us the link was gone until a power cycle. From the
outside that is indistinguishable from a crashed emulator, which is how it was misread twice —
including in R17, confidently, from a single negative BOOTSEL test.

**Fix.** Poll `cyw43_tcpip_link_status()` every 2 s and re-associate with exponential backoff
(5 s to 30 s), plus a 20 s patience limit on a JOIN/NOIP that never completes. `/status` reports
`wifi_reconnects`.

The reconnect is **asynchronous** — `cyw43_arch_wifi_connect_async()`, not
`cyw43_arch_wifi_connect_timeout_ms()`. The blocking variant blocks core0 for its whole timeout,
and core0 blocking is exactly what the new watchdog resets for, so a blocking reconnect would
convert a recoverable dropout into a reset loop. The two features have to be designed together.

**Lesson, and it is the same one as R17's own postscript.** Ping and HTTP failing says nothing
about whether the firmware is running. The cheap discriminators, in order: `wd_reboots` in
`/status` (a wedge that recovered leaves a count), the CDC device node's creation time (a reset
re-enumerates), and the 1200-baud touch (needs a live USB IRQ) — but treat a *negative* touch as
weak evidence, since the touch has its own failure modes.

## R20 — rosco's reset tap is an RC node, not a logic line (2026-09-26)

Automatic reset needed a tap point on rosco r1.23. The obvious one is wrong, and the right one
will destroy a GPIO if wired as a bare connection. Netlist reading by the rosco_m68k session
from `design/r1.2/kicad/rosco_m68k.net`; the arithmetic below was recomputed here and agrees.

**Not the RESET net (J3 pin 36).** A 68000 full reset needs RESET and HALT asserted together and
HALT is not on J3, so pulling RESET alone resets the MFP and the glue logic but leaves the CPU
running. That net also carries the CPU's own output from a RESET instruction, which a pull-down
would fight mid-program.

**The tap is the reset button's timing node** — S1 pin 1, equivalently 555 pin 2/6: held at 5V
by R11 (2k2), with C10 (100uF) to ground. Pulling it low triggers the 555, which stretches the
pulse and drives three 74LS01 open-collector gates that pull RESET and HALT low together. That
is exactly what the button does; nothing else sits on the node.

**The trap.** It is an RC timing node, not a logic line. In a BSS138 module the discharge
current flows HV -> FET -> LV -> **into the GPIO**. 100uF charged to 5V through a bare wire is
amps for an instant, far outside RP2040 pad limits. rosco's own button survives because R12
(270R) is in series with it.

So **~470R goes between HV1 and S1 pin 1**, and it is not optional:

| | |
|---|---|
| peak sink | 5V / 470R = **10.6 mA** (so the pin is set to 12mA drive) |
| node held at | 5 × 470/(470+2200) = **0.88 V** (555 triggers below 1.67 V) |
| time to trigger | 1.65 × (470‖2200) × 100uF = **64 ms** |
| recharge to 2/3 VCC | ~163 ms, which the 555 stretches by itself |

Hence `ROSCO_RESET_MS` is now **250 ms**, not 150, and short requests are raised to it rather
than honoured — under ~64 ms nothing happens at all, which would look like rosco ignoring the
reset. The module's own 10k to 5V is harmless in parallel with the 2k2.

**Presence detection, because the endpoint was lying.** `POST /rosco/reset` answered `ok:true`
while pulsing a pin connected to nothing, for days. A reset that silently does not happen is
indistinguishable from a host that ignored it, which is the same class of mistake as R19's "the
Pico crashed". The module's 10k pull-up to 3.3V on LV1 beats the RP2040's ~50k internal
pull-down, so engaging the pull-down and reading the pin distinguishes "shifter attached" from
"nothing attached". `rosco_reset_pulse()` now refuses and returns false if nothing is there, the
endpoint answers 503, and `/status` carries `reset_wired`.

**Verified on hardware, first attempt (2026-09-26).** With the 470R fitted, `/status` reported
`reset_wired: true` before anything was pulsed. `POST /rosco/reset` then produced, within one
second, a complete SD initialisation followed by a block read:

```
CMD0:1  CMD8:1  CMD55:1  CMD41:1  CMD58:1  CMD59:1  CMD17:1
txns 3   cmds 7   blocks 1   unknown 0   badend 0   rderr 0
```

A **single** CMD0 — against 6 on a manual reset earlier the same day and 100 when MISO was
idling low (R18). The debug loop no longer needs a human at the button: zero the counters, reset
the host, read the counters, all over HTTP.

## R21 — the host releases CS mid-byte, every time, and the OSR carried the leftover (2026-09-26)

After R18 fixed initialisation, a second CMD17 failed immediately: LBA 0 read completely (529
bytes) and the next read was abandoned after 8 bytes. rosco's side accounted for those 8 as
1 (`wait_for_card` saw 0xFF) + 6 (command) + 1, and that last byte must have had bit 7 clear and
been non-zero, because `BBSD_command` polls `while (result & 0x80)` and would otherwise have kept
clocking.

**The transmit log for that transaction was empty.** We handed the PIO nothing at all, so the
byte rosco accepted as an R1 did not come from the emulator. It came from the state machine.

**Measured, not deduced — but read wrongly at first.** Recording the program counter at every CS
release showed `midbyte_deasserts: 119 of 119` at **PC 8**, which is `wait 0 pin 1` inside the bit
loop, and it was taken as proof that rosco releases chip select part way through a byte every
time.

**That reading is wrong.** PC 8 is also where the program sits *after* the eighth bit, and since
rosco leaves SCK high between bytes (R15) that is the normal resting place at the end of a clean
byte. 119 of 119 is the tell: it is counting every ordinary release, not 119 mid-byte cuts. The
counter cannot distinguish the two, because the bit counter `y` is not readable from the CPU.

So the mechanism below is unproven. The fix did take a load from 1 block to 116 on identical
hardware and image, so something in it mattered — most plausibly the MISO re-park on every
release, or `pio_sm_restart()` clearing the ISR, rather than the stale-OSR story. Left here
because the fix is sound either way (nothing should carry across a transaction), but do not cite
the OSR explanation as established. Credit to the rosco_m68k session for catching it. At that point a word has
already been pulled into the OSR and is partly shifted out, and the program is stalled on a level
wait that only the next transaction's clocks can satisfy. So the next transaction's first clocks
finished shifting out **the tail of the previous block's data**.

`pio_sm_clear_fifos()` on deassert did not help: it empties the FIFOs and leaves the OSR alone.

Whether this was fatal depended on the leftover byte's value, which is why it looked
intermittent and why it appeared to track unrelated changes. A leftover of 0xFF is invisible —
it is what the host polls through anyway. A leftover with bit 7 clear is accepted as the R1 and
the read is abandoned. Block 0 of this image ends `55 AA`, and 0x55 is exactly such a byte.

**Fix.** On CS release: abort the DMA, clear the FIFOs, then `pio_sm_restart()` — which clears
the OSR, the ISR and the bit counters and releases the stall — and force the PC back to
`restart`. Then re-park MISO high, since restart leaves the pin at whatever the last OUT drove.
Every transaction now begins byte-aligned with nothing inherited.

`bus_acquire()` guaranteed exactly this before chip select moved into the PIO program, and the
guarantee was lost with it. That is the second bug from the same deletion — R18 was the first —
and both were silent, because the code that documented the invariant became unreachable while
the invariant still mattered.

**Result, same reset, same image:** 116 blocks, `unknown 0`, `badend 0`, `rderr 0`, every
transaction 531 bytes carrying exactly 1 command. Where the previous run stopped at 1 block.

**Pattern, now four for four.** Every bug in this feature has been "correct bytes, wrong time":
telemetry `printf` blocking mid-payload, R1 arriving before the token, MISO's idle level, and now
a byte straddling two transactions. The host-side test harness models the wire faithfully and has
no shift registers, no FIFOs and no notion of when chip select falls, so it cannot catch any of
them. Byte *ordering and timing* are part of this contract, not an implementation detail.


## R22 — the presence check held the host in reset (2026-09-26)

R20 added `rosco_reset_wired()` because `POST /rosco/reset` had been answering `ok:true` while
pulsing a pin wired to nothing. The check engages the RP2040's internal pull-down on the reset
pin for 200us and reads the level back: the module's 10k pull-up to 3.3V beats the internal ~50k,
so a high reading means the shifter is attached.

It was then called from the `/status` handler, on every request — and this session polls `/status`
every few seconds. **rosco was held in reset until the user disconnected the wire**, and booted
the moment they did.

The reset line is an RC timing node (R20): 100uF held at 5V through 2k2, feeding a 555. Repeatedly
tugging its low side is not a passive observation, and a 200us perturbation of a node whose
discharge time constant is 39ms is not obviously harmless. The precise arithmetic hardly matters —
**a diagnostic must not touch a reset line on a schedule.**

Split in two:

- `rosco_reset_pin_level()` — a plain pad read, no pulls, cannot disturb anything. This is what
  `/status` reports now, as `reset_idle_high`, and it is strictly more useful: it says whether the
  line is actually released, which is the failure that happened.
- `rosco_reset_wired()` — still available, still perturbs, now only from `/pins`, which is fetched
  deliberately. Documented as perturbing in the header so it is not wired into a poll again.

**This is the third time in this feature that an instrument broke what it measured**: telemetry
`printf` truncating payloads mid-block, the `/pins` PIO probes racing core1 (R17), and now this.
Each was added to make a silent failure visible, and each created a new one. The rule this feature
keeps relearning: separate passive reads from active probes, report the passive one by default, and
require a deliberate request for anything that drives a pin.

Note also that R20's honesty fix and this bug are the same change. Making the endpoint stop lying
was right; calling the new check from a polling path was not.

## R23 — GET /reset/state, because "the Pico is holding reset" needed checking, not assuming

With rosco reported as powered but held in reset by the Pico's output, `rosco_reset_pin_level()`
reading HIGH was not enough to settle it: a level read cannot distinguish a released input from a
pad that is misconfigured in some way that happens to read high.

`GET /reset/state` reads the silicon directly — `sio_hw->gpio_oe`, `sio_hw->gpio_out`, the
`padsbank0` pull-up/pull-down/input-enable/output-disable bits, and the `iobank0` function select:

```
pin 22   output_enable 0   output_value 0   pull_up 0   pull_down 0
input_enable 1   output_disable 0   funcsel 5 (SIO)   level 1
verdict: released: input, no pulls
```

**The pad is not driving and not pulling, and it reads high.** Whatever holds rosco in reset is
not this pin's output. That does not clear the *path* from it — the level-shifter channel or its
reference pins can still hold the node with the pin released — but it does move the search past
the firmware, and it is a fact rather than an inference.

Worth keeping as an endpoint. Three separate times this feature has produced a confident story
about a pin from indirect evidence: MISO's idle level (R18, direction set without a level), the
`/pins` probe perturbing what it measured (R22), and this. A register dump is eight words and
ends the argument.

Also moved `rosco_reset_init()` to the top of `main()`. It had been running on core1 after the SD
card and disk image were opened, several seconds in, leaving GP22 in the RP2040's pad reset state
— which has the internal pull-down enabled — for that whole window on every boot and reflash. A
pull-down on the pin controlling a reset line is wrong regardless of whether a given shifter
conducts at that level.

## R24 — SET PINS cannot drive an input, and a cached flag made it permanent (2026-09-26)

The verified park added after R23 immediately earned its keep: `miso_park_failed` reached **89**
with `miso_park_retries` at **0**. All eight attempts failing every time, and MISO measured low
with the bus idle, while `miso_driven` claimed the pin was an output. 1463 commands from rosco and
**zero** blocks read.

`SET PINS` only changes a pad's output **value**. With the pin direction set to input it drives
nothing, so the park silently did nothing and MISO rested wherever the line sat.

**Why it could never recover.** `miso_drive()` began with

```c
if (s->miso_driven == drive) return;
```

so once that cached flag disagreed with the hardware, nothing could put it right — every future
call to set the direction was skipped as redundant. And the hardware *can* change underneath it:
both `pio_sm_restart()` and `pio_sm_set_consecutive_pindirs()` work by injecting instructions and
temporarily rewriting PINCTRL, which is exactly what the R21 deassert path added.

Fix: `miso_park_high()` forces the direction unconditionally on every attempt before the SET, and
`miso_drive()` no longer has the fast path. The flag is a report of what was last asked for, never
a reason to skip asking. Two register writes on a path that runs between transactions.

Result: MISO idles high, `miso_park_failed` 0, `miso_park_retries` 0 — so the SET was never the
problem, the direction was.

**This is the real explanation for R18 and R21.** R18 saw MISO driven low at init and fixed it by
parking high there; R21 saw a load go from 1 block to 116 and credited a stale-OSR story it could
not prove. Both were this: a direction that was not what the code believed. A cached "we already
did that" is worse than no cache, because it converts a transient disagreement into a permanent
one — and it defeats exactly the retry that would otherwise paper over it.

**Note the sequence that found it.** R23's register dump, then a park that checked its own work,
then the counter. Three diagnostics, each one narrowing the claim, after several turns of confident
wrong theories. The counters were worth more than the reasoning.
