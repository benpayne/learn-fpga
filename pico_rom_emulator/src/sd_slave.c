/*
 * sd_slave.c — PIO transport for the SD card emulator.
 *
 * The central design decision here: the PIO state machine runs ONLY while chip
 * select is asserted.
 *
 * That falls out of two things rosco does. Its reset_card() clocks 10 bytes
 * with CS *high*, which a card must ignore — holding the SM disabled ignores
 * them for free. And a PIO `wait` cannot be interrupted, so a CS deassert
 * landing mid-byte would otherwise leave the program parked on an edge that
 * only the next transaction supplies, permanently off by some bits. Stopping
 * and restarting the SM on each CS edge makes byte alignment automatic at the
 * start of every transaction instead of something to reason about.
 *
 * CS is polled rather than interrupt-driven. This loop reacts within
 * nanoseconds while rosco needs microseconds between asserting CS and its
 * first clock edge (a 68k function call plus loop setup), so polling has
 * margin to spare and avoids putting a handler on the wrong core.
 */

#include "sd_slave.h"

#include <stdio.h>

#include "pico/stdlib.h"     /* get_absolute_time / to_ms_since_boot */
#include "hardware/gpio.h"
#include "hardware/dma.h"
#include "sd_slave.pio.h"

/* How long CS may sit low with no clock edges before we conclude the host is
 * not there. rosco's longest legitimate gap inside a transaction is orders of
 * magnitude shorter than this. */
#define HOST_IDLE_MS 1500

static void miso_drive(sd_slave_t *s, bool drive) {
    if (s->miso_driven == drive) {
        return;
    }
    pio_sm_set_consecutive_pindirs(s->pio, s->sm, s->pin_miso, 1, drive);
    s->miso_driven = drive;
}

/*
 * Chip select is handled by a GPIO interrupt, not by polling.
 *
 * Polling meant the state machine could be restarted several bit-times after CS
 * fell. The SCK-low guard stops us starting mid-BIT, but not mid-BYTE: begin at
 * bit 3 of the host's first byte and every boundary is three bits out for the
 * rest of the transaction. The host then frames nothing we recognise, and our
 * replies are shifted too, so it cannot read them either.
 *
 * That is why the firmware loader worked and a user program did not: the loader
 * clocks in a tight loop with predictable gaps, while a program has interrupts
 * and other work, so the CPU was late more often. Measured as 20 misframes in
 * 327 commands, each one a failed read, and the host has no retry.
 *
 * Interrupt latency is about a microsecond, comfortably inside the host's
 * inter-bit gap, so the restart now lands before the first clock rather than
 * somewhere in the middle of the first byte.
 */

/*
 * Re-entrancy guard for cs_transition().
 *
 * It is reached from two contexts on the same core: the polling loop and the
 * chip-select interrupt. Without a guard the interrupt can preempt the loop
 * midway through a transition — between stopping the state machine and
 * reconfiguring it, say — and the two interleave into a state neither intended.
 * That hung both cores hard enough that even the 1200-baud BOOTSEL reset stopped
 * working, which needs a physical replug to recover.
 *
 * A plain flag is sufficient here precisely because both contexts are on one
 * core: the interrupt cannot run while the loop holds it and then resume into the
 * middle of it. If the interrupt is dropped for that reason the loop re-checks
 * the pin level on its next pass, so no edge is lost permanently.
 */
static volatile bool cs_busy = false;

static void bus_release(sd_slave_t *s) {
    /*
     * MISO stays an OUTPUT, parked high, even with CS deasserted.
     *
     * It used to be released to high-Z here and only turned around in
     * bus_acquire(), after the poll loop noticed CS fall and five register
     * writes completed. Rosco asserts CS and starts clocking 2-5us later, and
     * core1 can be late by more than that — the SD card's DMA completion IRQ
     * runs on this core. Being late means the host's first sampled byte is not
     * 0xFF.
     *
     * That is fatal rather than untidy, because raw_sd_command_force() gates
     * every command except CMD0 (which passes force=true) behind
     * wait_for_card(), needing one byte reading EXACTLY 0xFF out of 100 tries.
     * Miss the turnaround and no command is ever clocked out: observed as
     * initialisation completing through CMD59 and then no CMD17, ever.
     *
     * Holding the pin high means 0xFF is on the wire from the moment CS
     * deasserts, through the CS-high gap, into the next assert — so a late
     * state-machine restart costs at most some mid-transaction bytes rather
     * than the whole command.
     *
     * Trade-off: a real card releases MISO when deselected, so this would
     * contend with a second device on CS1 sharing the line. Confirmed safe by
     * reading rosco's firmware: stage1 and stage2 never call
     * BBSPI_assert_cs1/deassert_cs1, and BBSPI_initialize only configures the
     * CS1 pin as an output (bbspi.c:29) without driving it. CS1 is reachable
     * only by a user program calling the SPI trap (TRAP #13, fn 6-14). If a
     * second device is ever fitted to J4, release MISO to high-Z while CS1 is
     * low instead of unconditionally holding it.
     */
    /* Stop any outgoing transfer before the FIFOs are cleared, or the channel
     * keeps writing into a machine that is no longer running. */
    if (s->dma_chan >= 0 && dma_channel_is_busy((uint)s->dma_chan)) {
        dma_channel_abort((uint)s->dma_chan);
        s->stat_dma_aborts++;
    }

    pio_sm_set_enabled(s->pio, s->sm, false);
    pio_sm_exec(s->pio, s->sm, pio_encode_set(pio_pins, 1));   /* park high */
    miso_drive(s, true);
    pio_sm_clear_fifos(s->pio, s->sm);
}

static void bus_acquire(sd_slave_t *s) {
    pio_sm_set_enabled(s->pio, s->sm, false);
    pio_sm_clear_fifos(s->pio, s->sm);
    pio_sm_restart(s->pio, s->sm);            /* clears ISR/OSR and bit counters */
    pio_sm_clkdiv_restart(s->pio, s->sm);
    pio_sm_exec(s->pio, s->sm, pio_encode_jmp(s->offset));

    /* MISO is already an output parked high (bus_release keeps it that way), so
     * there is no turnaround on this path and nothing to race. Re-park it
     * anyway: restart left the output register holding the last bit shifted
     * out, and the host may clock before the program's first OUT. */
    pio_sm_exec(s->pio, s->sm, pio_encode_set(pio_pins, 1));
    miso_drive(s, true);

    /*
     * Do not enable the state machine while SCK is high.
     *
     * The program's per-bit wait is `wait 1 pin 1` — a LEVEL wait, not an edge
     * wait. Starting with SCK already high satisfies it immediately and samples
     * a phantom bit, putting every byte boundary one bit early for the rest of
     * the transaction. The host then sends 40 00 00 00 00 95 and we frame
     * 4A FF FF FF FF FF: 0x4A is the trailing 0 of an argument byte followed by
     * the top seven bits of the 0x95 CRC. It decodes as a valid-looking CMD10,
     * our reply is shifted by a bit too, so the host never reads the 0x01 it
     * needs and initialisation fails 100 attempts running.
     *
     * The window exists because CS is polled and this core also services the
     * SD card's DMA completion interrupt, so the restart can land mid-clock.
     * Waiting for SCK low costs at most one half clock period and guarantees
     * the first `wait 1` catches a real rising edge.
     *
     * Bounded: if SCK is stuck high there is nothing to synchronise to, and
     * spinning forever here would take the emulator down.
     */
    /*
     * Bounded tightly, because this now runs in the chip-select INTERRUPT.
     *
     * The bound was 100000 iterations, roughly 0.8ms. That was tolerable in the
     * polling loop and is not in an interrupt handler: it blocks the SD card's
     * own DMA completion interrupt on this core, which showed up immediately as
     * "Notification wait timed out in spi_transfer" during the directory parse.
     *
     * Half a clock period is all that is needed — the host's bit time is around
     * a microsecond — so 2000 iterations (~16us) is generous and still short
     * enough not to disturb anything else.
     */
    uint32_t guard = 0;
    while (gpio_get(s->pin_sck) && ++guard < 2000u) {
        tight_loop_contents();
    }
    if (guard >= 2000u) {
        s->stat_sck_stuck_high++;
    }

    pio_sm_set_enabled(s->pio, s->sm, true);
}

bool sd_slave_bus_busy(const sd_slave_t *s) {
    return s->cs_active && !s->host_absent;
}

bool sd_slave_init(sd_slave_t *s, PIO pio, sd_emu_t *emu) {
    int sm = pio_claim_unused_sm(pio, false);
    if (sm < 0) {
        return false;
    }

    s->pio      = pio;
    s->sm       = (uint)sm;
    s->emu      = emu;
    s->pin_mosi = SD_SLAVE_PIN_MOSI;
    s->pin_sck  = SD_SLAVE_PIN_SCK;
    s->pin_miso = SD_SLAVE_PIN_MISO;
    s->pin_cs   = SD_SLAVE_PIN_CS;
    s->cs_active   = false;
    s->dma_chan    = -1;
    s->miso_driven = false;
    s->host_absent = false;
    s->last_activity_ms = 0;
    s->stat_transactions = 0;
    s->stat_rx_bytes = 0;
    s->stat_tx_bytes = 0;

    s->dma_chan = dma_claim_unused_channel(false);
    if (s->dma_chan < 0) {
        printf("[WIRE] no DMA channel free; responses will be CPU-fed and a "
               "stall can truncate a payload\n");
    }
    s->stat_dma_sends = 0;
    s->stat_dma_aborts = 0;

    s->offset = pio_add_program(pio, &sd_slave_program);
    sd_slave_program_init(pio, s->sm, s->offset,
                          s->pin_mosi, s->pin_sck, s->pin_miso, s->pin_cs);

    /* CS is a plain GPIO input we poll. Pulled up so an unconnected or
     * floating select reads as "not selected" rather than latching us into a
     * transaction that never clocks. */
    gpio_init(s->pin_cs);
    gpio_set_dir(s->pin_cs, GPIO_IN);
    gpio_pull_up(s->pin_cs);

    /* MISO driven high, and the state machine left RUNNING: it parks itself on
     * `jmp pin` until CS is asserted. */
    /* Strongest drive on MISO. It is the only line we source, it passes through
     * a series resistor, and the far end is a host input at the end of a
     * breadboard wire. The default 4mA leaves little margin if anything
     * downstream loads it. */
    gpio_set_drive_strength(s->pin_miso, GPIO_DRIVE_STRENGTH_12MA);
    gpio_set_slew_rate(s->pin_miso, GPIO_SLEW_RATE_FAST);

    miso_drive(s, true);
    pio_sm_set_enabled(s->pio, s->sm, true);

    /*
     * No GPIO interrupt here, deliberately.
     *
     * Handling CS by interrupt looked like the way to cut restart latency, but
     * gpio_set_irq_enabled_with_callback() installs a BANK-WIDE callback and the
     * cyw43 driver uses GPIO interrupts of its own. The two collide, and the
     * handler can end up running on core0 inside the network stack while core1 is
     * in the same code — which a single-core flag cannot guard. It hung both
     * cores twice, each time needing a physical BOOTSEL replug.
     *
     * The state machine waits on CS itself now (jmp pin in sd_slave.pio), so
     * alignment no longer depends on CPU latency at all and this code only has to
     * keep bookkeeping roughly in step.
     */
    return true;
}

/* Runs in interrupt context. Keep it short: PIO register writes and the bounded
 * SCK-low spin only, no printf, no card access. */
/* Runs in interrupt context. Kept short: PIO register writes and the bounded
 * SCK-low spin only — no printf, no card access. */
static void cs_transition(sd_slave_t *s, bool cs_low) {
    if (cs_low == s->cs_active || cs_busy) {
        return;
    }
    cs_busy = true;

    if (cs_low) {
        /* The state machine is already running and has synchronised itself on the
         * CS edge; nothing to restart. Only bookkeeping happens here. */
        sd_emu_cs_assert(s->emu);
        s->stat_transactions++;
        s->tx_log_count   = 0;
        s->txn_rx_start   = s->stat_rx_bytes;
        s->txn_cmds_start = s->emu->stat_commands;
    } else {
        /* Record what this transaction consisted of before tearing it down. */
        uint32_t bytes = s->stat_rx_bytes - s->txn_rx_start;
        uint32_t cmds  = s->emu->stat_commands - s->txn_cmds_start;
        uint8_t slot = s->txn_log_next % SD_SLAVE_TXN_LOG;
        s->txn_log[slot].bytes = (bytes > 0xFFFF) ? 0xFFFF : (uint16_t)bytes;
        s->txn_log[slot].cmds  = (cmds  > 0xFF)   ? 0xFF   : (uint8_t)cmds;
        s->txn_log_next = (uint8_t)((s->txn_log_next + 1) % SD_SLAVE_TXN_LOG);
        if (s->txn_log_count < SD_SLAVE_TXN_LOG) s->txn_log_count++;

        /* Abort any outgoing transfer the host walked away from, but leave the
         * state machine running — it resynchronises itself via jmp pin. */
        if (s->dma_chan >= 0 && dma_channel_is_busy((uint)s->dma_chan)) {
            dma_channel_abort((uint)s->dma_chan);
            s->stat_dma_aborts++;
        }
        pio_sm_clear_fifos(s->pio, s->sm);
        sd_emu_cs_deassert(s->emu);
    }

    s->cs_active        = cs_low;
    s->host_absent      = false;      /* an edge is proof of life either way */
    s->last_activity_ms = to_ms_since_boot(get_absolute_time());

    cs_busy = false;
}

void sd_slave_poll(sd_slave_t *s) {
    /* The state machine synchronises itself on CS via jmp pin; this only keeps
     * bookkeeping in step, which no longer has to be timely. */
    cs_transition(s, !gpio_get(s->pin_cs));

    if (!s->cs_active) {
        return;   /* bus idle; the program is parked on jmp pin */
    }

    /* CS is low. Believe it only while clocks are arriving — see host_absent in
     * the header. Releasing MISO here is what stops us back-powering an
     * unpowered host through its input protection diodes. */
    if (!s->host_absent) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if ((now - s->last_activity_ms) > HOST_IDLE_MS) {
            s->host_absent = true;
            miso_drive(s, false);
        }
    }

    /* Drain everything the wire has delivered. The program pushes with
     * PUSH NOBLOCK, so a byte is dropped rather than stalling the state machine
     * if we are late here. */
    while (!pio_sm_is_rx_fifo_empty(s->pio, s->sm)) {
        uint8_t b = (uint8_t)(pio_sm_get(s->pio, s->sm) & 0xFFu);
        s->stat_rx_bytes++;
        s->last_activity_ms = to_ms_since_boot(get_absolute_time());
        if (s->host_absent) {
            s->host_absent = false;
            miso_drive(s, true);
        }
        sd_emu_rx_byte(s->emu, b);
    }

    /*
     * Hand the whole queued response to DMA in one go, only once any previous
     * transfer has finished so a response is never spliced into one in flight.
     * Each byte becomes a word because the program shifts MISO out of the OSR's
     * most significant byte.
     */
    if (sd_emu_tx_pending(s->emu) &&
        (s->dma_chan < 0 || !dma_channel_is_busy((uint)s->dma_chan))) {

        uint32_t n = 0;
        while (sd_emu_tx_pending(s->emu) && n < SD_SLAVE_DMA_WORDS) {
            uint8_t b = sd_emu_tx_pop(s->emu);
            if (s->tx_log_count < SD_SLAVE_TX_LOG) {
                s->tx_log[s->tx_log_count++] = b;
            }
            s->dma_buf[n++] = ((uint32_t)b) << 24;
        }

        if (s->dma_chan >= 0) {
            dma_channel_config c = dma_channel_get_default_config((uint)s->dma_chan);
            channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
            channel_config_set_read_increment(&c, true);
            channel_config_set_write_increment(&c, false);
            channel_config_set_dreq(&c, pio_get_dreq(s->pio, s->sm, true));
            dma_channel_configure((uint)s->dma_chan, &c,
                                  &s->pio->txf[s->sm], s->dma_buf, n, true);
            s->stat_dma_sends++;
        } else {
            for (uint32_t i = 0; i < n; i++) {
                while (pio_sm_is_tx_fifo_full(s->pio, s->sm)) {
                    tight_loop_contents();
                }
                pio_sm_put(s->pio, s->sm, s->dma_buf[i]);
            }
        }
        s->stat_tx_bytes += n;
    }
}


bool sd_slave_read_pins(sd_slave_t *s, bool *cs, bool *sck, bool *mosi,
                        bool *miso, bool *miso_contended) {
    if (cs)   *cs   = gpio_get(s->pin_cs);
    if (sck)  *sck  = gpio_get(s->pin_sck);
    if (mosi) *mosi = gpio_get(s->pin_mosi);
    if (miso) *miso = gpio_get(s->pin_miso);
    if (!miso_contended) {
        return true;    /* levels only, and those are just pad reads */
    }
    *miso_contended = false;

    /* The contention test injects an instruction, so only with the bus idle —
     * the program is then parked on `jmp pin` and nothing is in flight. */
    if ((s->cs_active && !s->host_absent) || !s->miso_driven) {
        return false;
    }

    pio_sm_exec(s->pio, s->sm, pio_encode_set(pio_pins, 1));
    /* Let the pad settle; a series resistor into a capacitive load is slow
     * compared with a single instruction. */
    busy_wait_us(5);
    bool readback_high = gpio_get(s->pin_miso);

    if (miso) *miso = readback_high;
    if (miso_contended) *miso_contended = !readback_high;
    return true;
}

bool sd_slave_probe_miso(sd_slave_t *s, bool *pullup_reads, bool *pulldown_reads) {
    /*
     * Safe when chip select is released, and ALSO when it reads asserted but no
     * clocks are arriving — which is what an unpowered host looks like through
     * resistor dividers, since they pull every host-driven line to ground. That
     * case is exactly when these diagnostics are wanted, so refusing it made them
     * useless at the only moment they mattered.
     */
    if (s->cs_active && !s->host_absent) {
        return false;      /* a live transaction: do not disturb it */
    }

    /* Hand the pad back to the CPU so the pulls apply, then restore it to PIO. */
    miso_drive(s, false);
    gpio_set_function(s->pin_miso, GPIO_FUNC_SIO);
    gpio_set_dir(s->pin_miso, GPIO_IN);

    gpio_pull_up(s->pin_miso);
    busy_wait_us(200);                 /* 50k into stray capacitance is slow */
    bool pu = gpio_get(s->pin_miso);

    gpio_set_pulls(s->pin_miso, false, true);   /* pull-down only */
    busy_wait_us(200);
    bool pd = gpio_get(s->pin_miso);

    gpio_disable_pulls(s->pin_miso);
    gpio_set_function(s->pin_miso, GPIO_FUNC_PIO0);
    miso_drive(s, true);
    pio_sm_exec(s->pio, s->sm, pio_encode_set(pio_pins, 1));

    if (pullup_reads)   *pullup_reads   = pu;
    if (pulldown_reads) *pulldown_reads = pd;
    return true;
}

/*
 * Discharge a pin, release it to the pull-up, and count loops until it reads
 * high. Bounded so an externally-held-low pin cannot hang us.
 *
 * A single trial has no useful resolution: a bare pad is a couple of picofarads,
 * so it crosses the threshold in two or three iterations and an unconnected pin
 * and a lightly loaded one both read "1". RISE_TRIALS accumulates many trials so
 * the difference between them becomes a ratio worth comparing.
 */
#define RISE_TRIALS 256

static uint32_t rise_ticks_once(uint pin) {
    gpio_set_function(pin, GPIO_FUNC_SIO);
    gpio_disable_pulls(pin);
    gpio_set_dir(pin, GPIO_OUT);
    gpio_put(pin, 0);
    busy_wait_us(5);                  /* discharged; 256 trials follow */

    gpio_set_dir(pin, GPIO_IN);
    gpio_pull_up(pin);

    uint32_t t = 0;
    while (!gpio_get(pin) && t < 20000u) {
        t++;
    }
    gpio_disable_pulls(pin);
    return t;
}

static uint32_t rise_ticks(uint pin) {
    uint32_t total = 0;
    for (uint32_t i = 0; i < RISE_TRIALS; i++) {
        total += rise_ticks_once(pin);
    }
    return total;
}

bool sd_slave_measure_rise(sd_slave_t *s, uint32_t *miso_ticks,
                           uint32_t *ref_ticks) {
    /*
     * Safe when chip select is released, and ALSO when it reads asserted but no
     * clocks are arriving — which is what an unpowered host looks like through
     * resistor dividers, since they pull every host-driven line to ground. That
     * case is exactly when these diagnostics are wanted, so refusing it made them
     * useless at the only moment they mattered.
     */
    if (s->cs_active && !s->host_absent) {
        return false;      /* a live transaction: do not disturb it */
    }

    /* The reference pin is never used for anything, so measuring it is free. */
    uint32_t ref = rise_ticks(SD_SLAVE_REF_PIN);

    miso_drive(s, false);
    uint32_t m = rise_ticks(s->pin_miso);

    /* Hand MISO back to the state machine, driven high as before. */
    gpio_set_function(s->pin_miso, GPIO_FUNC_PIO0);
    miso_drive(s, true);
    pio_sm_exec(s->pio, s->sm, pio_encode_set(pio_pins, 1));

    if (miso_ticks) *miso_ticks = m;
    if (ref_ticks)  *ref_ticks  = ref;
    return true;
}

void sd_slave_service(sd_slave_t *s) {
    if (s->cs_active && !s->host_absent) {
        sd_emu_service(s->emu);
    }
}
