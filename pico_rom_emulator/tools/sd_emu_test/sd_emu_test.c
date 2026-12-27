/*
 * sd_emu_test.c — host-side test harness for the SD card emulator.
 *
 * This is not a generic SD test. It is a transcription of what rosco_m68k's
 * bbsd.c actually does, including its retry counts and its quirks, driven
 * against sd_emu.c. If this passes, the emulator satisfies the only host that
 * matters.
 *
 * Two fidelity details that are the whole point of the exercise:
 *
 *   1. MOSI during a read is NOT 0xFF. rosco's spi_read_byte() only toggles
 *      SCK and never touches COPI (research.md R4), so the line holds whatever
 *      the last transmitted bit left it. The harness models that, which is what
 *      exercises the emulator's command-framing rule.
 *
 *   2. The response byte is decided at the *start* of a byte and the received
 *      byte is complete at its *end*. xfer() below preserves that ordering, so
 *      the one-byte response latency of the real PIO path is present here too.
 *
 * Build and run:  make -C tools/sd_emu_test run
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "sd_emu.h"

/* ------------------------------------------------ backing image (the "card") */

#define IMAGE_BLOCKS 2048u          /* 1 MB, enough to exercise CSD maths */

static uint8_t *image;

/* Each block is filled with a pattern derived from its number, so a
 * misaddressed read is obvious rather than plausible. */
static void image_build(void) {
    image = malloc((size_t)IMAGE_BLOCKS * 512u);
    if (!image) { fprintf(stderr, "out of memory\n"); exit(1); }
    for (uint32_t b = 0; b < IMAGE_BLOCKS; b++) {
        for (uint32_t i = 0; i < 512; i++) {
            image[(size_t)b * 512 + i] = (uint8_t)(b * 7u + i * 3u + (b >> 8));
        }
    }
}

static bool image_read_block(uint32_t block, uint8_t *dst, void *ctx) {
    (void)ctx;
    if (block >= IMAGE_BLOCKS) return false;
    memcpy(dst, image + (size_t)block * 512u, 512u);
    return true;
}

/* ------------------------------------------------------- the simulated wire */

static sd_emu_t emu;

/* State of the MOSI line between transmissions — see fidelity note 1. */
static uint8_t mosi_static = 0xFF;

static bool cs_asserted = false;

/* One byte clocked on the wire. */
static uint8_t xfer(uint8_t mosi) {
    uint8_t miso = sd_emu_tx_pop(&emu);   /* decided before the byte starts */
    sd_emu_rx_byte(&emu, mosi);           /* complete when the byte ends    */

    /* The transport tops up the outgoing FIFO and only then runs deferred work,
     * so a command's R1 is on its way before a block fetch blocks. Modelled
     * here in the same order, because getting it wrong is the bug this exists
     * to catch: the host skips a 0xFE while polling for R1, so the token must
     * never be the first byte it can see. */
    sd_emu_service(&emu);

    mosi_static = (mosi & 1u) ? 0xFFu : 0x00u;
    return miso;
}

/* rosco's BBSPI_send_byte: drives MOSI, ignores MISO. */
static void spi_send_byte(uint8_t b) { (void)xfer(b); }

/* rosco's BBSPI_recv_byte: clocks SCK, samples MISO, and does NOT drive MOSI.
 * The comment in mfp_gpio_spi.h claims it sends 0xFF. It does not. */
static uint8_t spi_recv_byte(void) { return xfer(mosi_static); }

static void assert_cs(void) {
    if (!cs_asserted) { sd_emu_cs_assert(&emu); cs_asserted = true; }
}

static void deassert_cs(void) {
    if (cs_asserted) { sd_emu_cs_deassert(&emu); cs_asserted = false; }
}

/* ------------------------------------ rosco bbsd.c, transcribed faithfully */

#define BBSD_IDLE_TIMEOUT             20
#define BBSD_MAX_IDLE_RETRIES          5
#define BBSD_MAX_ACMD41_RETRIES      400
#define BBSD_COMMAND_WAIT_RETRIES    100
#define BBSD_COMMAND_RESPONSE_RETRIES 400
#define BBSD_BLOCK_START_TIMEOUT     200
#define BBSD_RESET_CYCLES             10

#define R1_READY_STATE     0x00
#define R1_IDLE_STATE      0x01
#define R1_ILLEGAL_COMMAND 0x04
#define BLOCK_START        0xFE

typedef enum { CARD_V1, CARD_V2, CARD_SDHC, CARD_UNKNOWN } card_type_t;

static bool wait_for_card(uint32_t nops) {
    for (uint32_t i = 0; i < nops; i++) {
        if (spi_recv_byte() == 0xFF) return true;
    }
    return false;
}

static void reset_card(void) {
    deassert_cs();
    /* 10 bytes clocked with CS HIGH. A card must ignore these entirely; here
     * that means not touching the emulator at all, exactly as the transport
     * achieves by keeping the PIO state machine stopped while CS is high. */
    for (int i = 0; i < BBSD_RESET_CYCLES; i++) {
        mosi_static = 0xFF;
    }
}

static uint8_t raw_sd_command_force(uint8_t command, uint32_t arg, bool force) {
    assert_cs();

    if (!wait_for_card(BBSD_COMMAND_WAIT_RETRIES) && !force) {
        return 0xFF;
    }

    spi_send_byte(command | 0x40);
    for (int8_t s = 24; s >= 0; s -= 8) {
        spi_send_byte((uint8_t)(arg >> s));
    }

    uint8_t crc = 0xFF;
    if (command == 0) crc = 0x95;
    if (command == 8) crc = 0x87;
    spi_send_byte(crc);

    uint8_t result = 0xFF;
    for (uint16_t i = 0;
         ((result = spi_recv_byte()) & 0x80) && i < BBSD_COMMAND_RESPONSE_RETRIES;
         i++);
    return result;
}

static uint8_t raw_sd_command(uint8_t command, uint32_t arg) {
    return raw_sd_command_force(command, arg, false);
}

static uint8_t raw_sd_acommand(uint8_t command, uint32_t arg) {
    raw_sd_command(55, 0);
    return raw_sd_command(command, arg);
}

static bool wait_for_block_start(void) {
    for (uint32_t i = 0; i < BBSD_BLOCK_START_TIMEOUT; i++) {
        uint8_t status = spi_recv_byte();
        if (status != 0xFF) {
            return status == BLOCK_START;
        }
    }
    return false;
}

static bool send_idle(void) {
    for (int i = 0; i < BBSD_IDLE_TIMEOUT; i++) {
        if (raw_sd_command_force(0, 0, true) == R1_IDLE_STATE) return true;
    }
    return false;
}

static card_type_t get_card_type(void) {
    if (raw_sd_command(8, 0x1AA) & R1_ILLEGAL_COMMAND) {
        return CARD_V1;
    }
    spi_recv_byte();
    spi_recv_byte();
    spi_recv_byte();
    uint8_t result = spi_recv_byte();
    return (result == 0xAA) ? CARD_V2 : CARD_UNKNOWN;
}

static bool try_acmd41(uint32_t nops, uint32_t supports) {
    for (uint32_t i = 0; i < nops; i++) {
        if (raw_sd_acommand(41, supports) == R1_READY_STATE) return true;
    }
    return false;
}

static card_type_t g_card_type;

static bool bbsd_initialize(void) {
    int idle_tries = 0;
    while (idle_tries++ < BBSD_MAX_IDLE_RETRIES) {
        reset_card();
        if (send_idle()) break;
        if (idle_tries == BBSD_MAX_IDLE_RETRIES) { deassert_cs(); return false; }
    }

    card_type_t t = get_card_type();
    if (t == CARD_UNKNOWN) { deassert_cs(); return false; }

    uint32_t supports = (t == CARD_V2) ? 0x40000000u : 0u;
    if (!try_acmd41(BBSD_MAX_ACMD41_RETRIES, supports)) { deassert_cs(); return false; }

    if (t == CARD_V2) {
        if (raw_sd_command(58, 0)) { deassert_cs(); return false; }
        if ((spi_recv_byte() & 0xC0) == 0xC0) t = CARD_SDHC;
        spi_recv_byte();
        spi_recv_byte();
        spi_recv_byte();
    }

    raw_sd_command(59, 0);   /* CRC off */
    g_card_type = t;
    deassert_cs();
    return true;
}

static bool bbsd_readreg(uint8_t command, uint8_t *buf) {
    bool result = false;
    if (!raw_sd_command(command, 0)) {
        if (wait_for_block_start()) {
            for (uint32_t i = 0; i < 16; i++) buf[i] = spi_recv_byte();
            spi_recv_byte();
            spi_recv_byte();
            result = true;
        }
    }
    deassert_cs();
    return result;
}

static bool bbsd_read_block(uint32_t block, uint8_t *buffer) {
    bool result = false;
    uint32_t addressable = (g_card_type == CARD_SDHC) ? block : (block << 9);

    if (raw_sd_command(17, addressable) || !wait_for_block_start()) goto finally;

    for (uint32_t i = 0; i < 512; i++) buffer[i] = spi_recv_byte();
    spi_recv_byte();
    spi_recv_byte();
    result = true;

finally:
    deassert_cs();
    return result;
}

/* rosco's BBSD_get_size(), CSD v2 branch. */
static uint32_t csd_decode_size_v2(const uint8_t csd[16]) {
    unsigned csd_ver = (csd[0] >> 6) & 0x3u;
    if (csd_ver != 1) return 0;
    uint32_t c_size = ((uint32_t)(csd[7] & 0x3F) << 16) |
                      ((uint32_t)csd[8] << 8) | csd[9];
    return (c_size + 1u) << 10;
}

/* ------------------------------------------ Beavix sd.c's block write */

static bool writer_fails = false;

static bool image_write_block(uint32_t block, const uint8_t *src, void *ctx) {
    (void)ctx;
    if (writer_fails || block >= IMAGE_BLOCKS) return false;
    memcpy(image + (size_t)block * 512u, src, 512u);
    return true;
}

/* Beavix's sd_write_one(): CMD24, token, data, CRC, then poll past 0xFF for
 * the data response and wait for not-busy. Returns the data response, 0xFF
 * if none came, or 0x100 | R1 if the command was refused. If abort_after is
 * set, chip select drops after that many data bytes. */
static unsigned beavix_write_block(uint32_t block, const uint8_t *data,
                                   int abort_after) {
    uint8_t r1 = raw_sd_command(24, block);
    if (r1 != 0) { deassert_cs(); return 0x100u | r1; }
    spi_send_byte(0xFE);
    for (int i = 0; i < 512; i++) {
        if (abort_after >= 0 && i == abort_after) { deassert_cs(); return 0xFF; }
        spi_send_byte(data[i]);
    }
    spi_send_byte(0xFF);
    spi_send_byte(0xFF);
    uint8_t resp = 0xFF;
    for (int i = 0; i < 2000 && resp == 0xFF; i++) resp = spi_recv_byte();
    for (int i = 0; i < 2000 && spi_recv_byte() != 0xFF; i++) { }
    deassert_cs();
    return resp;
}

/* ----------------------------------------------------------------- harness */

static int failures = 0;
static int checks = 0;

static void check(bool cond, const char *what) {
    checks++;
    if (cond) {
        printf("  ok    %s\n", what);
    } else {
        printf("  FAIL  %s\n", what);
        failures++;
    }
}

static void reset_emulator(void) {
    sd_emu_init(&emu, image_read_block, NULL, IMAGE_BLOCKS);
    mosi_static = 0xFF;
    cs_asserted = false;
}

int main(void) {
    image_build();

    printf("sd_emu against rosco_m68k bbsd.c\n\n");

    /* ---- 1. the full initialisation sequence ---- */
    printf("init sequence\n");
    reset_emulator();
    check(bbsd_initialize(), "BBSD_initialize() succeeds");
    check(g_card_type == CARD_SDHC, "card is detected as SDHC");

    /* ---- 2. CSD ---- */
    printf("\nCSD (CMD9)\n");
    uint8_t csd[16];
    check(bbsd_readreg(9, csd), "BBSD_readreg(9) succeeds");
    check(((csd[0] >> 6) & 3) == 1, "CSD_STRUCTURE reports v2.0");
    check(csd_decode_size_v2(csd) == IMAGE_BLOCKS,
          "BBSD_get_size() decodes the image size exactly");
    check((csd[6] & 0x80) == 0,
          "READ_BL_PARTIAL is 0, so rosco drains whole blocks");

    /* CMD10 is intentionally unimplemented — see the note in sd_emu.c. A
     * misframed CMD17 decodes as CMD10, and answering it would hand the host a
     * CID block it accepts as a data sector without checking any CRC. */
    printf("\nCID (CMD10) is not implemented, by design\n");
    {
        uint8_t cid[16];
        memset(cid, 0, sizeof(cid));
        check(!bbsd_readreg(10, cid),
              "CMD10 is not answered, so a misframe fails loudly");
    }

    /* ---- 3. block reads ---- */
    printf("\nblock reads (CMD17)\n");
    uint8_t buf[512];
    bool all_match = true;
    const uint32_t probes[] = {0, 1, 2, 63, 64, 1023, 1024, IMAGE_BLOCKS - 1};
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        uint32_t b = probes[i];
        if (!bbsd_read_block(b, buf) ||
            memcmp(buf, image + (size_t)b * 512u, 512u) != 0) {
            printf("        mismatch at block %u\n", b);
            all_match = false;
        }
    }
    check(all_match, "every probed block reads back byte-exact");

    /* Sequential run, the access pattern a filesystem actually produces. */
    all_match = true;
    for (uint32_t b = 0; b < 64; b++) {
        if (!bbsd_read_block(b, buf) ||
            memcmp(buf, image + (size_t)b * 512u, 512u) != 0) {
            all_match = false;
            break;
        }
    }
    check(all_match, "64 sequential blocks read back byte-exact");

    /* ---- 4. out-of-range block fails cleanly and leaves the card usable ---- */
    printf("\nerror handling\n");
    check(!bbsd_read_block(IMAGE_BLOCKS, buf),
          "a block past the end of the image fails");
    check(bbsd_read_block(5, buf) &&
          memcmp(buf, image + 5 * 512u, 512u) == 0,
          "the card still works after a failed read");

    /* ---- 5. CS dropped mid-block must not desynchronise anything ---- */
    printf("\nCS deassert mid-block\n");
    {
        uint32_t addressable = (g_card_type == CARD_SDHC) ? 9u : (9u << 9);
        check(raw_sd_command(17, addressable) == 0, "CMD17 accepted");
        check(wait_for_block_start(), "data token arrives");
        for (int i = 0; i < 100; i++) spi_recv_byte();   /* read part of it */
        deassert_cs();                                    /* then walk away  */

        check(bbsd_read_block(11, buf) &&
              memcmp(buf, image + 11 * 512u, 512u) == 0,
              "the next block read is unaffected");
    }

    /* ---- 6. unknown commands ---- */
    printf("\nunknown commands\n");
    /*
     * An unimplemented command gets NO response at all, so the host polls
     * 0xFF until it gives up and raw_sd_command returns 0xFF.
     *
     * This deliberately differs from a real card, which would answer with an
     * illegal-command R1. Command framing here is a heuristic — any byte
     * matching 01xxxxxx opens a frame — so noise on MOSI manufactures
     * commands, and answering them injects a junk byte into the middle of data
     * the host is reading. On rosco hardware 96 of 140 parsed commands were
     * spurious for exactly this reason. Silence makes them harmless.
     */
    check(raw_sd_command(1, 0) == 0xFF,
          "an unsupported command is ignored rather than answered");
    deassert_cs();
    check(bbsd_read_block(3, buf) &&
          memcmp(buf, image + 3 * 512u, 512u) == 0,
          "the card still works afterwards");

    /* ---- 7. a full re-init, as happens on a rosco reset ---- */
    printf("\nre-initialisation\n");
    check(bbsd_initialize(), "BBSD_initialize() succeeds a second time");
    check(g_card_type == CARD_SDHC, "still detected as SDHC");
    check(bbsd_read_block(42, buf) &&
          memcmp(buf, image + 42 * 512u, 512u) == 0,
          "reads work after re-init");

    /* ---- 8. the framing rule, stated as a property ---- */
    printf("\ncommand framing\n");
    /* Snapshot first: this test starts from a fresh emulator, which would
     * otherwise zero the counters reported at the end. */
    sd_emu_t totals = emu;
    reset_emulator();
    sd_emu_cs_assert(&emu);
    {
        /* Static MOSI - the only thing rosco's read path can produce - must
         * never be mistaken for a command, however much of it arrives. */
        uint32_t before = emu.stat_commands;
        for (int i = 0; i < 1000; i++) sd_emu_rx_byte(&emu, 0xFF);
        for (int i = 0; i < 1000; i++) sd_emu_rx_byte(&emu, 0x00);
        check(emu.stat_commands == before,
              "2000 static-line bytes are never parsed as a command");
    }

    /* ---- 9. advertised capacity must never exceed what we can serve ---- */
    /* ---- 8b. the end-bit rule ---- */
    printf("\nframe validation\n");
    {
        sd_emu_t t;
        sd_emu_init(&t, image_read_block, NULL, IMAGE_BLOCKS);
        sd_emu_cs_assert(&t);

        /* A well-formed CMD0 but with an even final byte: every real SD frame
         * ends with CRC7 << 1 | 1, so this cannot be a genuine command. */
        uint8_t bad[6] = {0x40, 0, 0, 0, 0, 0x94};
        for (int k = 0; k < 6; k++) sd_emu_rx_byte(&t, bad[k]);
        bool rejected = (t.stat_bad_endbit == 1) && (t.stat_commands == 0);

        /* The same frame with the end bit set must be accepted. */
        uint8_t good[6] = {0x40, 0, 0, 0, 0, 0x95};
        for (int k = 0; k < 6; k++) sd_emu_rx_byte(&t, good[k]);
        bool accepted = (t.stat_commands == 1);

        check(rejected, "a frame without the end bit is rejected");
        check(accepted, "the same frame with the end bit is accepted");
    }

    printf("\ncapacity reporting\n");
    {
        /* A CSD v2 expresses capacity only in 512KB units. The emulator must
         * round DOWN to that, never up, or rosco reads off the end of the
         * image. These sizes are all deliberately awkward. */
        /* Sizes at or above one unit. Below that the format has nothing to
         * say — C_SIZE = 0 already means 1024 blocks — so a sub-512KB card is
         * simply not representable and is handled as a separate property
         * below. sd_image_open() refuses such images for exactly this reason. */
        const uint32_t sizes[] = {
            1024,      /* exactly one unit              */
            2048,      /* exact multiple                */
            1500,      /* ragged: rounds down to 1024   */
            2047,      /* one block short of 2 units    */
            1025,      /* one block over 1 unit         */
            4096,      /* 2MB                           */
            1024u * 1024u,  /* 512MB                    */
        };
        bool never_over = true;
        for (size_t i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) {
            sd_emu_t t;
            sd_emu_init(&t, image_read_block, NULL, sizes[i]);

            uint8_t c[16];
            /* Drive CMD9 through the real path so we test what rosco sees. */
            sd_emu_cs_assert(&t);
            uint8_t cmd9[6] = {0x40|9, 0, 0, 0, 0, 0xFF};
            for (int k = 0; k < 6; k++) sd_emu_rx_byte(&t, cmd9[k]);
            while (sd_emu_tx_pop(&t) != SD_TOKEN_BLOCK_START) { }
            for (int k = 0; k < 16; k++) c[k] = sd_emu_tx_pop(&t);

            uint32_t advertised = csd_decode_size_v2(c);
            if (advertised > sizes[i]) {
                printf("        %u blocks -> advertises %u (OVER)\n",
                       sizes[i], advertised);
                never_over = false;
            }
        }
        check(never_over,
              "advertised capacity never exceeds the image, at every "
              "representable size");

        /* The sub-512KB case. The CSD will claim 512KB because it cannot say
         * less, so the safety property is not about the advertised number: it
         * is that no read can ever return data that is not there. Every read
         * must fail with the error token instead. */
        {
            bool all_fail = true;
            const uint32_t tiny[] = {0, 1, 512, 1023};
            for (size_t i = 0; i < sizeof(tiny)/sizeof(tiny[0]); i++) {
                sd_emu_t t;
                sd_emu_init(&t, image_read_block, NULL, tiny[i]);
                sd_emu_cs_assert(&t);
                uint8_t cmd17[6] = {0x40|17, 0, 0, 0, 0, 0xFF};
                for (int k = 0; k < 6; k++) sd_emu_rx_byte(&t, cmd17[k]);
                sd_emu_service(&t);
                (void)sd_emu_tx_pop(&t);                  /* R1 */
                if (sd_emu_tx_pop(&t) == SD_TOKEN_BLOCK_START) {
                    all_fail = false;                     /* served data! */
                }
            }
            check(all_fail,
                  "an image too small to represent serves no data at all");
        }

        /* And the bounds check must agree with what was advertised, so a host
         * that trusts the CSD and reads the last block succeeds. */
        sd_emu_t t;
        sd_emu_init(&t, image_read_block, NULL, 1500);
        uint8_t c[16];
        sd_emu_cs_assert(&t);
        uint8_t cmd9[6] = {0x40|9, 0, 0, 0, 0, 0xFF};
        for (int k = 0; k < 6; k++) sd_emu_rx_byte(&t, cmd9[k]);
        while (sd_emu_tx_pop(&t) != SD_TOKEN_BLOCK_START) { }
        for (int k = 0; k < 16; k++) c[k] = sd_emu_tx_pop(&t);
        uint32_t advertised = csd_decode_size_v2(c);

        sd_emu_cs_deassert(&t);
        sd_emu_cs_assert(&t);
        uint32_t last = advertised - 1u;
        uint8_t cmd17[6] = {0x40|17,
                            (uint8_t)(last >> 24), (uint8_t)(last >> 16),
                            (uint8_t)(last >> 8),  (uint8_t)last, 0xFF};
        for (int k = 0; k < 6; k++) sd_emu_rx_byte(&t, cmd17[k]);
        sd_emu_service(&t);            /* the fetch is deferred; transport runs it */
        uint8_t r1 = sd_emu_tx_pop(&t);
        uint8_t tok = sd_emu_tx_pop(&t);
        check(r1 == SD_R1_IDLE && tok == SD_TOKEN_BLOCK_START,
              "the last block the CSD advertises is actually readable");
    }

    /* ---- writes (CMD24, Beavix) ---- */
    printf("\nblock writes (CMD24)\n");
    {
        uint8_t data[512], back[512];
        /* Every byte looks like a command start (01xxxxxx) and odd: the
         * framing must stay off while a block arrives. */
        for (int i = 0; i < 512; i++) data[i] = (uint8_t)(0x41 + (i % 0x3E) * 1) | 1u;

        reset_emulator();                 /* no writer: read only */
        check(bbsd_initialize(), "init");
        check(beavix_write_block(5, data, -1) == 0x1FF,
              "read-only card: CMD24 gets no R1");

        reset_emulator();
        sd_emu_set_writer(&emu, image_write_block, NULL);
        check(bbsd_initialize(), "init with a writer");
        check(beavix_write_block(5, data, -1) == SD_DATA_ACCEPTED,
              "write is accepted (0x05)");
        check(memcmp(image + 5 * 512, data, 512) == 0,
              "the image holds exactly the data written");
        check(bbsd_read_block(5, back) && memcmp(back, data, 512) == 0,
              "reading the block back returns it");
        check(emu.stat_blocks_written == 1 && emu.stat_unknown_cmds == 0,
              "one block written, no spurious commands from the data");

        uint8_t before[512];
        memcpy(before, image + 6 * 512, 512);
        for (int i = 0; i < 512; i++) data[i] ^= 0x5A;
        check(beavix_write_block(6, data, 100) == 0xFF,
              "chip select dropped mid-block: no data response");
        check(memcmp(image + 6 * 512, before, 512) == 0,
              "... and nothing was written");
        check(bbsd_read_block(7, back) &&
              memcmp(back, image + 7 * 512, 512) == 0,
              "the next read works");

        writer_fails = true;
        check(beavix_write_block(6, data, -1) == SD_DATA_WRITE_ERROR,
              "a failed backing-store write answers 0x0D");
        writer_fails = false;

        check(beavix_write_block(IMAGE_BLOCKS, data, -1) ==
              (0x100u | SD_R1_ADDRESS_ERROR),
              "a block past the end is refused with an address error");

        check(beavix_write_block(6, data, -1) == SD_DATA_ACCEPTED &&
              memcmp(image + 6 * 512, data, 512) == 0,
              "writes work again afterwards");
    }

    printf("\n%d checks, %d failures\n", checks, failures);
    if (failures == 0) {
        printf("\nemulator statistics from this run:\n");
        printf("  commands      %u\n", totals.stat_commands);
        printf("  blocks read   %u\n", totals.stat_blocks_read);
        printf("  read errors   %u\n", totals.stat_read_errors);
        printf("  unknown cmds  %u\n", totals.stat_unknown_cmds);
    }
    return failures == 0 ? 0 : 1;
}
