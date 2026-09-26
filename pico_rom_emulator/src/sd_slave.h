/*
 * sd_slave.h — PIO transport for the SD card emulator.
 *
 * Owns the wire: drives sd_slave.pio, watches chip select, and shuttles bytes
 * between the PIO FIFOs and the protocol state machine in sd_emu.c.
 */

#ifndef SD_SLAVE_H
#define SD_SLAVE_H

#include <stdbool.h>
#include <stdint.h>

#include "hardware/pio.h"
#include "sd_emu.h"

/* Room for the largest response: R1 + token + 512 + 2 CRC = 515, rounded up. */
#define SD_SLAVE_DMA_WORDS 544

/*
 * Default pins. These are the GP16-21 block that 001 used for the FPGA SPI
 * link and the READY/RESET handshake, all free now that the FPGA side is gone.
 *
 * Constraint: SD_SLAVE_PIN_SCK must be SD_SLAVE_PIN_MOSI + 1. The PIO program
 * addresses SCK as `pin 1` relative to the IN base, which is MOSI.
 *
 * LEVEL SHIFTING IS NOT OPTIONAL. rosco runs 5V logic and RP2040 GPIO is not
 * 5V tolerant, so MOSI, SCK and CS must come down through shifters. MISO can
 * go back up directly: 3.3V clears the MFP's 2.0V TTL input-high threshold.
 * See specs/006-rosco-sd-emulator/research.md R7.
 */
#ifndef SD_SLAVE_PIN_MOSI
#define SD_SLAVE_PIN_MOSI  18
#endif
#ifndef SD_SLAVE_PIN_SCK
#define SD_SLAVE_PIN_SCK   19
#endif
#ifndef SD_SLAVE_PIN_MISO
#define SD_SLAVE_PIN_MISO  20
#endif
#ifndef SD_SLAVE_PIN_CS
#define SD_SLAVE_PIN_CS    21
#endif

typedef struct {
    PIO       pio;
    uint      sm;
    uint      offset;
    uint      pin_mosi, pin_sck, pin_miso, pin_cs;
    bool      cs_active;        /* mirrors the last CS level we acted on */

    /*
     * Host-presence tracking.
     *
     * Two problems share one answer. Holding MISO driven high (needed so
     * wait_for_card() always sees 0xFF) pushes current through the host's input
     * protection diodes into its 5V rail whenever the host is unpowered — back
     * powering, and a known cause of odd reset behaviour. And with passive
     * resistor dividers on the host-driven lines, an unpowered host pulls CS to
     * ground through the lower resistor, which beats the RP2040's ~50k internal
     * pull-up: CS then reads ASSERTED forever, so the emulator would sit
     * permanently mid-transaction and never release the card for an upload.
     *
     * So CS low is only believed while clocks are actually arriving. Chip select
     * held low with no edges for host_idle_ms means the host is absent: MISO is
     * released to high-Z and the bus is reported idle. Any CS edge or any byte
     * received brings it straight back.
     */
    bool      miso_driven;
    bool      host_absent;
    uint32_t  last_activity_ms;
    sd_emu_t *emu;

    /*
     * Per-CS-transaction accounting. A transaction of ~100 bytes carrying zero
     * commands is what wait_for_card() looks like when it times out, which
     * silently withholds the command that would have followed.
     */
#define SD_SLAVE_TXN_LOG 8
    struct { uint16_t bytes; uint8_t cmds; } txn_log[SD_SLAVE_TXN_LOG];
    uint8_t   txn_log_next;
    uint8_t   txn_log_count;
    uint32_t  txn_rx_start;
    uint32_t  txn_cmds_start;

    /* diagnostics */
    uint32_t  stat_transactions;
    uint32_t  stat_rx_bytes;
    uint32_t  stat_tx_bytes;
    /*
     * The outgoing response is clocked out by DMA, not by the CPU.
     *
     * Feeding the 4-deep TX FIFO byte by byte meant a 512-byte payload needed
     * core1 to be scheduled continuously for ~514 byte-times. Every stall found
     * so far — a printf, a receive-FIFO block, an SD read — truncated or
     * corrupted a payload, and the host checks no CRC, so a late byte is
     * accepted as data. DMA removes the CPU from the payload entirely: the
     * response is assembled in full, converted once, and handed to hardware.
     *
     * Each byte occupies a whole word because the PIO shifts out of the OSR's
     * most significant byte.
     */
    int       dma_chan;
    uint32_t  dma_buf[SD_SLAVE_DMA_WORDS];
    uint32_t  stat_dma_sends;
    uint32_t  stat_dma_aborts;


    /*
     * State of the state machine at the moment chip select was released.
     *
     * The program's PC says whether a byte was in progress. Offsets 2..10 are
     * `mov x` through `jmp y--`, i.e. a word has been pulled into the OSR and is
     * partway shifted out; 0, 1, 11 and 12 sit on byte boundaries. A deassert at
     * 2..10 used to leave the machine stalled on `wait 1 pin 1` with real data
     * still in the OSR, and the NEXT transaction's first clocks would shift that
     * out — a leftover data byte where the host expects 0xFF. It is now reset,
     * but the counter stays: it says how often the host walks away mid-byte,
     * which is the condition that made it possible.
     */
    /*
     * Times the MISO park had to be retried, and times it failed outright.
     *
     * Parking was a single pio_sm_exec(SET PINS,1) whose effect was never
     * checked, and MISO was measured LOW with the bus verifiably idle (cs high,
     * cs_active false) — which is fatal, because wait_for_card needs 0xFF. An
     * injected instruction is not guaranteed to take: the state machine may be
     * stalled on a blocking instruction at that moment, in which case the write
     * to SMx_INSTR is consumed by the stall rather than executed. So the park is
     * now read back and retried, and both outcomes are counted.
     */
    uint32_t  stat_miso_park_retries;
    uint32_t  stat_miso_park_failed;

    uint8_t   stat_deassert_pc;
    uint8_t   stat_deassert_txlvl;
    uint32_t  stat_midbyte_deasserts;

    /* The first bytes we hand to the PIO after a CS assert, in order. Receive
     * logging shows what the host sent; this shows what it should have read
     * back, which is the other half needed to explain a host that accepts our
     * R1 and then rejects the next byte. */
#define SD_SLAVE_TX_LOG 24
    uint8_t   tx_log[SD_SLAVE_TX_LOG];
    uint8_t   tx_log_count;
} sd_slave_t;

/*
 * Claim a PIO state machine, load the program and start watching CS.
 * Returns false if no state machine was free.
 */
bool sd_slave_init(sd_slave_t *s, PIO pio, sd_emu_t *emu);

/*
 * Service the wire. Must be called in a tight loop on a core that has nothing
 * else to do — it never blocks. Handles CS edges, drains the RX FIFO into the
 * emulator, and tops the TX FIFO back up from it.
 *
 * Missing a deadline here is safe by construction: an unserviced TX FIFO
 * clocks out 0xFF, which SD defines as idle/busy and which rosco polls for
 * anyway. Lateness costs a retry, never correctness.
 */
void sd_slave_poll(sd_slave_t *s);

/* True when the bus should be considered busy: CS asserted AND the host looks
 * alive. Pass this to sd_image_service() rather than cs_active, or an absent
 * host holding CS low through a divider would block image swaps forever. */
bool sd_slave_bus_busy(const sd_slave_t *s);

/*
 * Instantaneous pin levels, plus a MISO contention check.
 *
 * Reads the pads directly, so it sees what is actually on the wire rather than
 * what we intended to drive. The contention check parks MISO high and reads it
 * back: with a series resistor in line, a host that is wrongly DRIVING that pin
 * (e.g. its GPIO direction register corrupted, so what should be an input is an
 * output) shows up as a pin we cannot pull high. That is otherwise invisible from
 * this side and looks exactly like the host ignoring our replies.
 *
 * Only performs the check while chip select is released, since it injects an
 * instruction into the state machine and must not disturb a live transaction.
 * Returns false if it declined for that reason.
 */
bool sd_slave_read_pins(sd_slave_t *s, bool *cs, bool *sck, bool *mosi,
                        bool *miso, bool *miso_contended);

/*
 * Probe what is downstream of MISO, which the plain level read cannot see: it
 * samples our own pad, on our side of any series resistor.
 *
 * Releases MISO and reads it with the internal pull-up, then with the pull-down,
 * then restores it. The ~50k internal resistors are large enough that a 330R in
 * series is negligible, so this sees the far node:
 *
 *   pu=1, pd=0   high impedance downstream — a normal host input, OR an open
 *                circuit. This probe cannot tell those apart; both are high-Z.
 *   pu=0         something downstream is pulling LOW hard enough to beat a 50k
 *                pull-up. That is a fault.
 *   pd=1         something downstream is DRIVING high.
 *
 * Only runs with chip select released, and restores the driven-high state before
 * returning, so a transaction starting immediately afterwards is unaffected.
 */
bool sd_slave_probe_miso(sd_slave_t *s, bool *pullup_reads, bool *pulldown_reads);

/*
 * Distinguish "open circuit" from "normal host input", which the static probe
 * cannot: both are high impedance.
 *
 * Discharges the pin, then releases it to the internal ~50k pull-up and counts
 * how long it takes to read high. That time is set by the capacitance on the
 * node, and a connected wire plus a host input carries far more of it than a bare
 * pad — tens of picofarads against a few. So the two differ by roughly an order
 * of magnitude.
 *
 * A raw count means nothing on its own, so the same measurement is taken on
 * SD_SLAVE_REF_PIN, which is deliberately left unconnected. That is the
 * open-circuit baseline on this exact board at this exact temperature:
 *
 *   miso_ticks close to ref_ticks   nothing attached to MISO
 *   miso_ticks well above           a wire and a load are present
 */
#ifndef SD_SLAVE_REF_PIN
#define SD_SLAVE_REF_PIN 16      /* unused since the FPGA link was removed */
#endif

bool sd_slave_measure_rise(sd_slave_t *s, uint32_t *miso_ticks,
                           uint32_t *ref_ticks);

/* Run the emulator's deferred work. Call right after sd_slave_poll(), never
 * before: the ordering is the point — see block_pending in sd_emu.h. */
void sd_slave_service(sd_slave_t *s);

#endif /* SD_SLAVE_H */
