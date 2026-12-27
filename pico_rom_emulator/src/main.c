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
#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"

#include "sd_storage.h"
#include "sd_image.h"
#include "sd_emu.h"
#include "sd_slave.h"
#include "web_server.h"
#include "serial_bridge.h"
#include "rosco_reset.h"
#include "snapshot.h"

static sd_emu_t   emu;
static sd_slave_t slave;

/*
 * Hang recovery.
 *
 * On 2026-09-24 the firmware stopped answering the network, and the LAN could
 * not even resolve its MAC, while the USB device stayed enumerated the whole
 * time. USB re-enumerates on every reset, so the absence of a new enumeration
 * proved the chip had NOT rebooted: something was wedged, and clearing it
 * needed a physical replug. There was no watchdog, so there was also no record
 * of it afterwards — only an inference from timestamps.
 *
 * Core0 is the only core that pets the watchdog, and it does so only while
 * core1's heartbeat is fresh. That covers both cores with one timer:
 *
 *   core0 wedged  -> nobody pets it            -> reset
 *   core1 wedged  -> core0 sees a stale beat,
 *                    records which core, stops -> reset
 *
 * core1's loop never blocks by design (sd_slave_poll and friends), so a stale
 * heartbeat is a real fault and not just a busy pass. The margin is wide
 * regardless: CORE1_STALE_MS is many thousands of loop iterations.
 *
 * The count survives the reset in a watchdog scratch register, which keeps its
 * contents across a watchdog reboot, so /status can report that this happened
 * and which core caused it instead of the evidence being lost.
 */
#define WD_TIMEOUT_MS    8000   /* RP2040 maximum is ~8.38 s */
#define CORE1_STALE_MS   4000

#define WD_SCRATCH_MAGIC 0x52534431u   /* "RSD1" */
#define WD_SCRATCH_TAG   4
#define WD_SCRATCH_CNT   5
#define WD_SCRATCH_WHO   6

static volatile uint32_t core1_beat_ms;

/* Set once core1 has the emulator on the wire. Declared here because both
 * the probe handshake below and the watchdog on core0 gate on it. */
static volatile bool slave_running = false;

/*
 * Wire probes, requested by core0 and executed on core1.
 *
 * sd_slave_probe_miso(), sd_slave_measure_rise() and the contention check in
 * sd_slave_read_pins() do not merely read pins: they inject instructions into
 * the state machine, flip pad directions and change pull-ups. All of that
 * belongs to core1, which owns the wire.
 *
 * Calling them straight from the HTTP handler — which is what /pins did when it
 * was written — is a cross-core race on the PIO and pad registers, and the SDK
 * helpers involved take hardware spinlocks with interrupts disabled. That is
 * consistent with the failure that prompted the watchdog above: the chip stayed
 * enumerated on USB but serviced no interrupts at all, so even the SDK's
 * 1200-baud BOOTSEL request was ignored. A deadlock with interrupts masked
 * looks exactly like that; a crash would not have kept the USB device alive.
 *
 * So core0 asks, core1 performs the probe between transactions, and core0 reads
 * the result. Same shape as wifi_cfg_ready and the image lease: one owner, no
 * locks.
 */
typedef enum {
    PROBE_NONE = 0,
    PROBE_MISO_PULLS,
    PROBE_RISE_TIME,
    PROBE_CONTENTION,
} probe_kind_t;

static struct {
    volatile probe_kind_t req;
    volatile bool         done;
    volatile bool         ok;
    volatile bool         pu, pd, contended;
    volatile uint32_t     miso_ticks, ref_ticks;
} probe;

/* Ask core1 for a probe and wait for it. Bounded: core1 declines while chip
 * select is asserted, and the host may hold it for a long time. */
static bool probe_request(probe_kind_t kind) {
    if (!slave_running || probe.req != PROBE_NONE) {
        return false;
    }
    probe.done = false;
    probe.ok   = false;
    probe.req  = kind;

    absolute_time_t deadline = make_timeout_time_ms(500);
    while (!probe.done && !time_reached(deadline)) {
        tight_loop_contents();
    }
    if (!probe.done) {
        probe.req = PROBE_NONE;   /* give up; core1 may never have looked */
        return false;
    }
    return probe.ok;
}

/* Runs on core1 only, and only with the bus idle. */
static void probe_service(void) {
    probe_kind_t kind = probe.req;
    if (kind == PROBE_NONE || slave.cs_active) {
        return;
    }
    bool ok = false;
    switch (kind) {
    case PROBE_MISO_PULLS: {
        bool pu = false, pd = false;
        ok = sd_slave_probe_miso(&slave, &pu, &pd);
        probe.pu = pu; probe.pd = pd;
        break;
    }
    case PROBE_RISE_TIME: {
        uint32_t m = 0, r = 0;
        ok = sd_slave_measure_rise(&slave, &m, &r);
        probe.miso_ticks = m; probe.ref_ticks = r;
        break;
    }
    case PROBE_CONTENTION: {
        bool c = false;
        ok = sd_slave_read_pins(&slave, NULL, NULL, NULL, NULL, &c);
        probe.contended = c;
        break;
    }
    default:
        break;
    }
    probe.ok   = ok;
    probe.req  = PROBE_NONE;
    probe.done = true;
}

uint32_t rosco_wd_reboots(void)   { return watchdog_hw->scratch[WD_SCRATCH_CNT]; }
uint32_t rosco_wd_last_core(void) { return watchdog_hw->scratch[WD_SCRATCH_WHO]; }

/*
 * WiFi credentials, read by core1 and consumed by core0.
 *
 * FatFs here is built with FF_FS_REENTRANT = 0, so only one core may be inside
 * it. Core1 owns the card, so it reads wifi.cfg during its own init — before
 * the emulator starts — and core0 waits for the result rather than opening the
 * file itself.
 *
 * A mutex would be the wrong tool. Blocking core1 while core0 held the card
 * could underrun the PIO TX FIFO in the middle of a 512-byte payload, and
 * rosco would silently read 0xFF as data. Late responses are safe in this
 * design; late *payload* is not.
 */
static char wifi_ssid[64];
static char wifi_password[64];
static char wifi_hostname[64];
static volatile bool wifi_cfg_ready = false;

/* Set once core1 has the wire up, so core0 can report status without reaching
 * into core1's state. */
bool rosco_sd_is_running(void) {
    return slave_running;
}

uint32_t rosco_sd_image_blocks(void) {
    return sd_image_num_blocks();
}

/*
 * Wire activity, for bring-up against real rosco hardware.
 *
 * Without these the only signal is "rosco sees a card" or "it doesn't", which
 * cannot distinguish no clock edges at all (wiring, level shifters, wrong pin)
 * from edges that never frame a command (bit alignment, clock polarity) from
 * commands that parse but whose reads fail (protocol or image).
 */
void rosco_sd_get_wire_stats2(uint32_t *bad_endbit, uint32_t *read_errors,
                              uint32_t *byte_addressed) {
    if (bad_endbit)      *bad_endbit      = emu.stat_bad_endbit;
    if (read_errors)     *read_errors     = emu.stat_read_errors;
    if (byte_addressed)  *byte_addressed  = emu.stat_byte_addressed;
}

/* Pin levels and the MISO contention check, for diagnosing the host's side. */
/*
 * Instantaneous levels are plain pad reads and safe from either core; the
 * contention check is not, so it goes through core1.
 */
bool rosco_sd_read_pins(bool *cs, bool *sck, bool *mosi, bool *miso,
                        bool *contended) {
    if (!sd_slave_read_pins(&slave, cs, sck, mosi, miso, NULL)) {
        return false;
    }
    if (contended) {
        *contended = probe_request(PROBE_CONTENTION) ? probe.contended : false;
    }
    return true;
}

void rosco_sd_get_bus_state(bool *cs_active, bool *host_absent,
                            bool *miso_driven) {
    if (cs_active)   *cs_active   = slave.cs_active;
    if (host_absent) *host_absent = slave.host_absent;
    if (miso_driven) *miso_driven = slave.miso_driven;
}

bool rosco_sd_measure_rise(uint32_t *m, uint32_t *r) {
    if (!probe_request(PROBE_RISE_TIME)) {
        return false;
    }
    if (m) *m = probe.miso_ticks;
    if (r) *r = probe.ref_ticks;
    return true;
}

bool rosco_sd_probe_miso(bool *pu, bool *pd) {
    if (!probe_request(PROBE_MISO_PULLS)) {
        return false;
    }
    if (pu) *pu = probe.pu;
    if (pd) *pd = probe.pd;
    return true;
}

/* Bytes we handed the PIO during the current/last transaction. */
void rosco_sd_get_tx_log(char *dst, int cap) {
    int p = 0; dst[0] = '\0';
    for (int i = 0; i < slave.tx_log_count && p < cap - 4; i++) {
        p += snprintf(dst + p, cap - p, "%s%02x", p ? "." : "", slave.tx_log[i]);
    }
}

/* Block numbers the host requested, oldest first. */
/* Zero every counter, then reset rosco — so a capture covers exactly one boot
 * of the host and nothing from before it. */
bool rosco_sd_reset_host(uint32_t hold_ms) {
    sd_emu_reset_stats(&emu);
    slave.stat_transactions = 0;
    slave.stat_rx_bytes     = 0;
    slave.stat_tx_bytes     = 0;
    slave.txn_log_count     = 0;
    slave.txn_log_next      = 0;
    return rosco_reset_pulse(hold_ms);
}

void rosco_sd_get_park_stats(uint32_t *retries, uint32_t *failed) {
    if (retries) *retries = slave.stat_miso_park_retries;
    if (failed)  *failed  = slave.stat_miso_park_failed;
}

void rosco_sd_get_pio_state(uint8_t *pc, uint8_t *txlvl, uint32_t *midbyte) {
    if (pc)      *pc      = slave.stat_deassert_pc;
    if (txlvl)   *txlvl   = slave.stat_deassert_txlvl;
    if (midbyte) *midbyte = slave.stat_midbyte_deasserts;
}

bool rosco_sd_reset_set_mode(bool assert_high, bool idle_drive) {
    return rosco_reset_set_mode(assert_high, idle_drive);
}

void rosco_sd_reset_get_mode(bool *assert_high, bool *idle_drive) {
    rosco_reset_get_mode(assert_high, idle_drive);
}

void rosco_sd_reset_pad_state(uint32_t *out) {
    rosco_reset_pad_state(out);
}

/* Safe on any schedule: a plain pad read. */
bool rosco_sd_reset_level(void) {
    return rosco_reset_pin_level();
}

/* Perturbs the line — on request only, never from routine status. */
bool rosco_sd_reset_wired(void) {
    return rosco_reset_wired();
}

void rosco_sd_get_lba_log(char *dst, int cap) {
    int p = 0; dst[0] = '\0';
    for (int i = 0; i < emu.lba_log_count && p < cap - 12; i++) {
        p += snprintf(dst + p, cap - p, "%s%lu", p ? " " : "",
                      (unsigned long)emu.lba_log[i]);
    }
}

/* Recent CS transactions as "bytes/cmds" pairs. ~100/0 means wait_for_card()
 * timed out and the command that would have followed was never sent. */
void rosco_sd_get_txn_log(char *dst, int cap) {
    int p = 0; dst[0] = '\0';
    for (int i = 0; i < slave.txn_log_count && p < cap - 12; i++) {
        p += snprintf(dst + p, cap - p, "%s%u/%u", p ? " " : "",
                      slave.txn_log[i].bytes, slave.txn_log[i].cmds);
    }
}

/* Raw bytes of recent unimplemented frames, as "4a.00.00.00.00.ff ..." */
void rosco_sd_get_frame_log(char *dst, int cap) {
    int p = 0;
    dst[0] = '\0';
    for (int i = 0; i < emu.frame_log_count && p < cap - 24; i++) {
        const uint8_t *f = emu.frame_log[i];
        p += snprintf(dst + p, cap - p, "%s%02x.%02x.%02x.%02x.%02x.%02x",
                      p ? " " : "", f[0], f[1], f[2], f[3], f[4], f[5]);
    }
}

/* Copies the per-index command histogram out for /status. */
void rosco_sd_get_cmd_hist(uint16_t *dst, int n) {
    for (int i = 0; i < n && i < 64; i++) {
        dst[i] = emu.stat_cmd_count[i];
    }
}

void rosco_sd_get_wire_stats(uint32_t *transactions, uint32_t *rx, uint32_t *tx,
                             uint32_t *commands, uint32_t *blocks,
                             uint32_t *unknown, uint8_t *last_cmd) {
    if (transactions) *transactions = slave.stat_transactions;
    if (rx)           *rx           = slave.stat_rx_bytes;
    if (tx)           *tx           = slave.stat_tx_bytes;
    if (commands)     *commands     = emu.stat_commands;
    if (blocks)       *blocks       = emu.stat_blocks_read;
    if (unknown)      *unknown      = emu.stat_unknown_cmds;
    if (last_cmd)     *last_cmd     = emu.stat_last_cmd;
}

/* ---------------------------------------------------------------- core 1 */

static void core1_entry(void) {
    /*
     * Short delay only.
     *
     * This was 2000ms, to let USB CDC enumerate so the boot messages below are
     * not lost. But it delayed serving by two seconds on top of SD init, and
     * rosco probes its card within about 1s of power-on — so on any
     * simultaneous power-up the Pico could not possibly be ready in time, and
     * rosco would see a dead card no matter what.
     *
     * Serving promptly matters more than a complete log: the log can be
     * recaptured by rebooting the Pico alone, whereas losing the race means the
     * host gives up before the card exists. Early lines may now be missing from
     * a USB capture.
     */
    sleep_ms(250);
    printf("[CORE1] SD card emulator starting\n");

    /*
     * Retry the card, because the common failure here is transient.
     *
     * rosco's reset can brown the Pico out (a power-integrity issue on the
     * shifter rails, still open), and the Pico then reboots WHILE rosco is
     * hammering its SD bus — which is exactly the condition that makes the
     * Pico's own SD init fail. One attempt meant coming up with no card, hence
     * no wifi.cfg, hence no WiFi and no way to read the counters without a
     * reflash. Every debug cycle cost one.
     *
     * rosco gives up after a few hundred milliseconds, so waiting and trying
     * again usually succeeds.
     */
    bool card_ok = false;
    for (int attempt = 1; attempt <= 6 && !card_ok; attempt++) {
        if (sd_init()) {
            card_ok = true;
            break;
        }
        printf("[CORE1] SD init failed (attempt %d of 6); retrying in 1.5s\n",
               attempt);
        sleep_ms(1500);
    }

    if (!card_ok) {
        printf("[CORE1] SD card unavailable after 6 attempts - nothing to "
               "serve\n");
    } else {
        sd_print_dir("/");
        sd_print_dir("/rosco");
    }

    /* Read wifi.cfg while core1 is the only user of the card. Core0 is NOT
     * released yet — see the note where wifi_cfg_ready is finally set. */
    sd_read_wifi_config(wifi_ssid, wifi_password, wifi_hostname);

    bool img_ok = false;
    for (int attempt = 1; attempt <= 3 && !img_ok; attempt++) {
        if (sd_image_open()) { img_ok = true; break; }
        printf("[CORE1] image open failed (attempt %d of 3); retrying\n",
               attempt);
        sleep_ms(1000);
    }

    if (!img_ok) {
        printf("[CORE1] no disk image at %s; rosco will see an empty card\n",
               SD_IMAGE_PATH);
    } else {
        /* Parse the image's root directory now, while core1 is still the only
         * user of the card. The web UI serves this from cache; it must never
         * reach for the card itself. */
        sd_image_refresh_listing();
    }

    sd_emu_init(&emu, sd_image_read_block, NULL, sd_image_num_blocks());
    sd_emu_set_writer(&emu, sd_image_write_block, NULL);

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

    /*
     * Only now release core0 to bring up WiFi.
     *
     * cyw43_arch_init() claims PIO0, DMA channels and DMA IRQs. The SD driver
     * waits on a DMA completion IRQ, and irq_set_enabled() is per-core, so
     * core0 reconfiguring DMA interrupts while core1 is mid-transfer leaves
     * core1 waiting on a notification that never arrives:
     *
     *   Notification wait timed out in spi_transfer
     *   assertion "success" failed: sd_spi.c, line 106, sd_spi_write
     *
     * Signalling right after reading wifi.cfg left a small overlap that
     * happened not to be hit. Adding the link-map walk and the second volume
     * mount widened it enough to fail every boot. Core1 finishing all its card
     * work first removes the overlap rather than narrowing it again.
     */
    __sev();
    wifi_cfg_ready = true;

    /* The hot loop. sd_slave_poll() never blocks, and sd_image_service() does
     * nothing unless a swap is pending and the bus has gone quiet - so the
     * cost of checking it every pass is a compare against a flag. */
    uint32_t last_reported_cmds = 0;
    bool     seen_first_edge = false;
    absolute_time_t next_report = make_timeout_time_ms(1000);

    while (true) {
        core1_beat_ms = to_ms_since_boot(get_absolute_time());

        sd_slave_poll(&slave);
        sd_slave_service(&slave);   /* deferred block fetch, after R1 is queued */
        sd_image_service(sd_slave_bus_busy(&slave));
        probe_service();            /* core0's /pins requests, bus idle only */

        /*
         * Bring-up telemetry, and it must NEVER run while a transaction is in
         * flight.
         *
         * printf here goes to USB CDC, which BLOCKS when the host is not
         * draining the buffer. A block read has to keep feeding the PIO for 514
         * byte-times; stalling anywhere in that window truncates the payload,
         * and the host cannot recover because BBSD_read_block clocks all 512
         * data bytes plus CRC unconditionally once it has seen the 0xFE token.
         *
         * That is exactly what happened: block 0 read completely, then the
         * one-second timer fired during the block 2048 payload, printf blocked,
         * and only 5 of 512 data bytes went out. Both the transmit and receive
         * counts stopped at the same instant, which is what gave it away. The
         * diagnostics were breaking the thing they were measuring.
         *
         * So all reporting waits for chip select to be deasserted. An idle bus
         * cannot be mid-payload.
         */
        bool bus_idle = !slave.cs_active;

        if (bus_idle && !seen_first_edge && slave.stat_rx_bytes > 0) {
            seen_first_edge = true;
            printf("[WIRE] first activity from the host: CS asserted, "
                   "%lu bytes clocked\n", (unsigned long)slave.stat_rx_bytes);
        }
        if (bus_idle && time_reached(next_report)) {
            next_report = make_timeout_time_ms(1000);
            if (emu.stat_commands != last_reported_cmds) {
                last_reported_cmds = emu.stat_commands;
                printf("[WIRE] cs=%lu rx=%lu tx=%lu cmds=%lu blocks=%lu "
                       "unknown=%lu badend=%lu rderr=%lu last=0x%02X\n",
                       (unsigned long)slave.stat_transactions,
                       (unsigned long)slave.stat_rx_bytes,
                       (unsigned long)slave.stat_tx_bytes,
                       (unsigned long)emu.stat_commands,
                       (unsigned long)emu.stat_blocks_read,
                       (unsigned long)emu.stat_unknown_cmds,
                       (unsigned long)emu.stat_bad_endbit,
                       (unsigned long)emu.stat_read_errors,
                       emu.stat_last_cmd);
                /* Which indices actually arrived. Only the non-zero ones, so
                 * this stays one short line. */
                printf("[WIRE] cmds seen:");
                for (int i = 0; i < 64; i++) {
                    if (emu.stat_cmd_count[i]) {
                        printf(" CMD%d=%u", i, emu.stat_cmd_count[i]);
                    }
                }
                printf("\n");
            }
        }
    }
}

/* ---------------------------------------------------------------- core 0 */

int main(void) {
    stdio_init_all();

    /*
     * Release rosco's reset line FIRST, before anything slow.
     *
     * This used to run on core1 after the SD card and the disk image were
     * opened, which is several seconds in. Until then GP22 sat in the RP2040's
     * pad reset state, which has the internal pull-down enabled — a pull-down on
     * the pin that controls a reset line, for seconds, on every boot and every
     * reflash. Whether a given level-shifter module conducts at that level is
     * beside the point; the line has to be explicitly released before anything
     * else happens. It also makes core0 the pin's only owner, which it already
     * was for pulsing it.
     */
    rosco_reset_init();

    /* Was the last boot a watchdog reset, and if so, which core stalled?
     * Scratch survives a watchdog reboot but holds junk after power-on, so a
     * magic word distinguishes the two. */
    if (watchdog_caused_reboot() &&
        watchdog_hw->scratch[WD_SCRATCH_TAG] == WD_SCRATCH_MAGIC) {
        watchdog_hw->scratch[WD_SCRATCH_CNT]++;
        printf("[WD] recovered from a hang (count %lu, stalled core %lu)\n",
               (unsigned long)watchdog_hw->scratch[WD_SCRATCH_CNT],
               (unsigned long)watchdog_hw->scratch[WD_SCRATCH_WHO]);
    } else {
        watchdog_hw->scratch[WD_SCRATCH_TAG] = WD_SCRATCH_MAGIC;
        watchdog_hw->scratch[WD_SCRATCH_CNT] = 0;
        watchdog_hw->scratch[WD_SCRATCH_WHO] = 0;
    }

    multicore_launch_core1(core1_entry);

    /* Wait for core1 to hand over the credentials it read from the card.
     * Bounded, because the emulator is the point of this firmware and must
     * come up even if the card is missing entirely. */
    absolute_time_t deadline = make_timeout_time_ms(15000);
    while (!wifi_cfg_ready && !time_reached(deadline)) {
        tight_loop_contents();
    }
    if (!wifi_cfg_ready) {
        printf("[CORE0] core1 never reported WiFi config; skipping web UI\n");
    } else if (!web_server_init(wifi_ssid, wifi_password, wifi_hostname)) {
        printf("[CORE0] WiFi init failed, running without web UI\n");
        printf("[CORE0] The SD card emulator is unaffected and still "
               "serving.\n");
    }

    serial_bridge_init();

    /*
     * Armed only now. Everything above is legitimately slow — core1's card
     * work, then WiFi association — and would trip an 8 s timer on a cold boot
     * with no card or no access point.
     */
    watchdog_enable(WD_TIMEOUT_MS, true);

    while (true) {
        uint32_t now  = to_ms_since_boot(get_absolute_time());
        uint32_t beat = core1_beat_ms;

        if (!slave_running || (now - beat) < CORE1_STALE_MS) {
            /* Before slave_running, core1 is still doing card init and is not
             * yet beating; it has its own bounded deadline above. */
            watchdog_update();
        } else {
            /* Leave the record before going down. If core0 is the one that
             * wedges, it never gets here and this stays 0. */
            watchdog_hw->scratch[WD_SCRATCH_WHO] = 1;
        }

        web_server_poll();
        snapshot_poll();
        serial_bridge_poll();
        sleep_ms(1);
    }

    return 0;
}
