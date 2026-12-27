/*
 * sd_emu.c — SD card (SPI mode) device-side state machine.
 *
 * Everything here is driven by rosco's actual driver, not by the SD spec in
 * general. The sequence bbsd.c performs is:
 *
 *   reset_card()      CS high, 10 x 0xFF          (ignored: CS is not asserted)
 *   send_idle()       CMD0  -> expects R1 == 0x01, up to 20 attempts
 *   get_card_type()   CMD8 arg 0x1AA -> R1, then 4 bytes, last must be 0xAA
 *   try_acmd41()      CMD55 then CMD41 arg 0x40000000, until R1 == 0x00
 *   (V2 only)         CMD58 -> R1 == 0, then 4 OCR bytes, byte0 & 0xC0 == 0xC0
 *                              signals SDHC
 *   (optional)        CMD9  -> R1 == 0, 0xFE, 16 CSD bytes, 2 CRC
 *                     CMD59 -> R1 == 0 (CRC off)
 *   BBSD_read_block() CMD17 -> R1 == 0, poll to 0xFE, 512 data, 2 CRC
 *
 * Beavix also writes, one block at a time:
 *
 *   CMD24 -> R1 == 0; host sends 0xFE, 512 data, 2 CRC; polls past 0xFF for
 *            the data response (0x05), then waits for 0xFF (not busy)
 *
 * Two behaviours of that driver shape this file:
 *
 * 1. Before every command rosco calls wait_for_card(), which reads bytes until
 *    it sees 0xFF. After a command it reads until bit 7 of the response is
 *    clear. So "nothing queued" must read as 0xFF, and any number of 0xFFs
 *    before a real response is not just tolerated but expected. We therefore
 *    never need to be fast.
 *
 * 2. rosco's recv path never drives MOSI at all (research.md R4) — the comment
 *    in mfp_gpio_spi.h claiming it sends 0xFF is wrong. MOSI simply holds
 *    whatever the last transmitted bit left it, so every byte we see while the
 *    host is reading is 0x00 or 0xFF. Command framing therefore cannot rely on
 *    fill bytes; it keys on (b & 0xC0) == 0x40, which no static line can
 *    produce.
 */

#include "sd_emu.h"

#include <string.h>

/* ---------------------------------------------------------------- tx queue */

static void txq_reset(sd_emu_t *e) {
    e->txq_head = 0;
    e->txq_tail = 0;
}

static void txq_push(sd_emu_t *e, uint8_t b) {
    if (e->txq_tail < SD_EMU_TXQ_SIZE) {
        e->txq[e->txq_tail++] = b;
    }
    /* Overflow cannot happen with the responses below (max 515 into 640) and
     * silently dropping is the right failure anyway: a short response reads as
     * a timeout at the host rather than as corrupt data. */
}

static void txq_push_n(sd_emu_t *e, const uint8_t *p, uint16_t n) {
    for (uint16_t i = 0; i < n; i++) {
        txq_push(e, p[i]);
    }
}

bool sd_emu_tx_pending(const sd_emu_t *e) {
    return e->txq_head < e->txq_tail;
}

uint8_t sd_emu_tx_pop(sd_emu_t *e) {
    if (e->txq_head < e->txq_tail) {
        uint8_t b = e->txq[e->txq_head++];
        if (e->txq_head == e->txq_tail) {
            txq_reset(e);
        }
        return b;
    }
    return SD_IDLE_BYTE;
}

/* ------------------------------------------------------------------- CSD */

/*
 * CSD version 2.0, which is what an SDHC card reports.
 *
 * rosco decodes this with the BBSDCard_CSD2 bitfield struct in bbsd.h, on a
 * big-endian m68k where bitfields pack MSB-first, so the layout below maps
 * directly onto that struct.
 *
 * Two fields matter to behaviour rather than cosmetics:
 *
 *   csd_ver (byte 0, bits 7:6) must be 01. BBSD_get_size() returns 0 for
 *   anything else, and sd_partial_read_p() falls through to false.
 *
 *   read_bl_partial (byte 6, bit 7) is deliberately 0. It sets rosco's
 *   can_partial_read, and with it false BBSD_read_data() drains the whole
 *   512-byte block plus CRC instead of dropping CS mid-block. That keeps every
 *   CS deassert on a block boundary, which is the easier contract for us to
 *   honour. (sd_emu still copes with a mid-block deassert — see
 *   sd_emu_cs_deassert — but there is no reason to invite one.)
 */
static void build_csd(const sd_emu_t *e, uint8_t csd[16]) {
    /* CSD v2 encodes capacity as (C_SIZE + 1) * 1024 blocks of 512 bytes,
     * which is exactly how BBSD_get_size() decodes it: (c_size + 1) << 10.
     *
     * The representable granularity is therefore 512KB, and sd_emu_init() has
     * already rounded num_blocks down to a multiple of 1024 so that what we
     * advertise here and what serve_block() will actually serve are the same
     * number. Without that rounding an image of, say, 512 blocks would be
     * advertised as 1024 and rosco could read off the end of it. */
    uint32_t c_size = e->num_blocks / 1024u;
    c_size = (c_size > 0) ? (c_size - 1) : 0;
    if (c_size > 0x3FFFFF) {
        c_size = 0x3FFFFF;  /* 22-bit field; caps the report at ~2TB */
    }

    memset(csd, 0, 16);
    csd[0]  = 0x40;                        /* CSD_STRUCTURE = 1 (v2.0)        */
    csd[1]  = 0x0E;                        /* TAAC (unused for SDHC)          */
    csd[2]  = 0x00;                        /* NSAC                            */
    csd[3]  = 0x32;                        /* TRAN_SPEED = 25 MHz             */
    csd[4]  = 0x5B;                        /* CCC[11:4]                       */
    csd[5]  = 0x59;                        /* CCC[3:0]=5, READ_BL_LEN=9 (512) */
    csd[6]  = 0x00;                        /* READ_BL_PARTIAL = 0 (see above) */
    csd[7]  = (uint8_t)((c_size >> 16) & 0x3F);
    csd[8]  = (uint8_t)((c_size >> 8) & 0xFF);
    csd[9]  = (uint8_t)(c_size & 0xFF);
    csd[10] = 0x7F;                        /* ERASE_BLK_EN=1, SECTOR_SIZE hi  */
    csd[11] = 0x80;                        /* SECTOR_SIZE lo, WP_GRP_SIZE=0   */
    csd[12] = 0x0A;                        /* R2W_FACTOR=2, WRITE_BL_LEN hi   */
    csd[13] = 0x40;                        /* WRITE_BL_LEN lo (=9)            */
    csd[14] = 0x00;                        /* file format group etc.          */
    csd[15] = 0x01;                        /* CRC7 << 1 | 1; rosco ignores it */
}

/* --------------------------------------------------------------- commands */

static void respond_r1(sd_emu_t *e, uint8_t r1) {
    txq_push(e, r1);
}

/* R3 (OCR) and R7 (interface condition) are both R1 followed by four bytes. */
static void respond_r1_plus4(sd_emu_t *e, uint8_t r1,
                             uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) {
    txq_push(e, r1);
    txq_push(e, b0);
    txq_push(e, b1);
    txq_push(e, b2);
    txq_push(e, b3);
}

static uint8_t current_r1(const sd_emu_t *e) {
    return e->idle ? SD_R1_IDLE : SD_R1_READY;
}

/* A 512-byte staging buffer for the block being served. Static rather than on
 * the stack: this runs on core1, whose stack is 4KB, and 001's boot_manager.c
 * is already on record as having put a 7936-byte buffer there. */
static uint8_t block_buf[512];

/*
 * Assemble the ENTIRE CMD17 response — R1, data token, 512 bytes, 2 CRC — in a
 * single pass, after the backing-store read has completed.
 *
 * Sending the R1 early and the token later looks reasonable and is not: it
 * leaves a window, the length of the read, in which the token is the first real
 * byte the host can see. The host polls for R1 with `while (result & 0x80)`, and
 * 0xFE has bit 7 SET, so it discards the token as "still busy", takes the first
 * DATA byte as the R1 instead, and then aborts because the byte after that is
 * neither 0xFF nor 0xFE. Block 0 is an MBR beginning with zeroes, so that reads
 * as 0x00 and the transfer dies after 14 bytes.
 *
 * That failure is timing-dependent — the same block read succeeded on one run
 * and failed on the next — which is exactly why the fix is to make the ordering
 * impossible to get wrong rather than fast enough to usually work. While the
 * read is in progress the queue is empty, so the host sees 0xFF, and it allows
 * 400 such bytes before giving up against our ~1ms read.
 */
static void serve_block(sd_emu_t *e, uint32_t block) {
    /* Record the request whether or not it succeeds. */
    e->lba_log[e->lba_log_next % SD_EMU_LBA_LOG] = block;
    e->lba_log_next = (uint8_t)((e->lba_log_next + 1) % SD_EMU_LBA_LOG);
    if (e->lba_log_count < SD_EMU_LBA_LOG) e->lba_log_count++;

    /*
     * Detect a host that has decided we are an SD v1 card.
     *
     * We advertise SDHC, so CMD17's argument is a block index. A host that
     * concluded v1 — which rosco does if CMD8's R1 comes back with the
     * ILLEGAL_COMMAND bit, including from a garbage read while we were
     * rebooting — sends a BYTE offset instead, i.e. block << 9.
     *
     * This must be detected rather than guessed at. Reinterpreting the argument
     * would risk serving plausible-looking wrong data: with byte addressing,
     * block 1 arrives as 512 and would be served as block 512. Failing the read
     * is recoverable; silently returning the wrong sector to a filesystem is
     * not. So the suspicion is counted and reported, and the read still fails.
     */
    if (block >= e->num_blocks && (block & 0x1FFu) == 0 &&
        (block >> 9) < e->num_blocks) {
        e->stat_byte_addressed++;
    }

    if (block >= e->num_blocks || e->read_block == NULL) {
        /* R1 first, then a data error token: bit 0 = error. The host's
         * wait_for_block_start() sees a non-0xFF byte that is not 0xFE and
         * gives up cleanly. */
        e->stat_read_errors++;
        txq_push(e, current_r1(e));
        txq_push(e, 0x09);
        return;
    }

    if (!e->read_block(block, block_buf, e->read_ctx)) {
        e->stat_read_errors++;
        txq_push(e, current_r1(e));
        txq_push(e, 0x09);
        return;
    }

    txq_push(e, current_r1(e));          /* R1 and token are now inseparable */
    txq_push(e, SD_TOKEN_BLOCK_START);
    txq_push_n(e, block_buf, 512);
    txq_push(e, 0xFF);   /* CRC16 high — rosco reads and discards both */
    txq_push(e, 0xFF);   /* CRC16 low */
    e->stat_blocks_read++;
}

static void log_frame(sd_emu_t *e);

/* Keep the raw bytes of a frame, answered or not. */
static void log_frame(sd_emu_t *e) {
    uint8_t slot = e->frame_log_next % SD_EMU_FRAME_LOG;
    for (int i = 0; i < 6; i++) {
        e->frame_log[slot][i] = e->cmd[i];
    }
    e->frame_log_next = (uint8_t)((e->frame_log_next + 1) % SD_EMU_FRAME_LOG);
    if (e->frame_log_count < SD_EMU_FRAME_LOG) {
        e->frame_log_count++;
    }
}

static void execute_command(sd_emu_t *e) {
    uint8_t  cmd = e->cmd[0] & 0x3F;
    uint32_t arg = ((uint32_t)e->cmd[1] << 24) | ((uint32_t)e->cmd[2] << 16) |
                   ((uint32_t)e->cmd[3] << 8)  | (uint32_t)e->cmd[4];

    bool is_acmd = e->acmd_pending;
    e->acmd_pending = false;

    e->stat_commands++;
    e->stat_last_cmd = is_acmd ? (uint8_t)(cmd | 0x80) : cmd;
    if (e->stat_cmd_count[cmd] < 0xFFFF) {
        e->stat_cmd_count[cmd]++;
    }

    if (is_acmd) {
        switch (cmd) {
        case 41:  /* ACMD41 — initialise. rosco loops until this reads 0x00. */
            /* A real card returns 0x01 for a while first. Returning ready on
             * the first attempt is legal and saves rosco up to 400 retries. */
            e->idle = false;
            respond_r1(e, SD_R1_READY);
            return;
        default:
            /* Silence, not a response — see the note on the plain-command
             * default below. */
            e->stat_unknown_cmds++;
            return;
        }
    }

    switch (cmd) {
    case 0:   /* GO_IDLE_STATE */
        e->idle = true;
        respond_r1(e, SD_R1_IDLE);
        break;

    case 8:   /* SEND_IF_COND. rosco checks only that the last byte echoes the
               * check pattern it sent, and treats R1 bit 2 as "V1 card". */
        respond_r1_plus4(e, current_r1(e),
                         0x00, 0x00,
                         (uint8_t)((arg >> 8) & 0x0F),   /* voltage accepted */
                         (uint8_t)(arg & 0xFF));         /* check pattern    */
        break;

    /*
     * CMD10 (SEND_CID) is deliberately NOT implemented.
     *
     * It was added earlier on a wrong conclusion that rosco wanted the CID; it
     * appears nowhere in bbsd.c. Leaving it in is worse than useless, because a
     * MISFRAMED CMD17 decodes as CMD10, and answering it returns R1 = 0 then
     * 0xFE then 16 CID bytes — which the host accepts as a data sector. It does
     * not check the CRC, so that is silent corruption of whatever it is loading.
     * An unimplemented command gets no reply, the host times out, and the read
     * fails loudly instead.
     */

    case 9:   /* SEND_CSD */
        {
            uint8_t csd[16];
            build_csd(e, csd);
            respond_r1(e, current_r1(e));
            txq_push(e, SD_TOKEN_BLOCK_START);
            txq_push_n(e, csd, 16);
            txq_push(e, 0xFF);   /* CRC */
            txq_push(e, 0xFF);
        }
        break;

    case 17:  /* READ_SINGLE_BLOCK. We report SDHC, so arg is a block index
               * and needs no scaling — rosco's BBSD_read_block() already
               * passes the raw block number for BBSD_CARD_TYPE_SDHC.
               *
               * Queue NOTHING here — not even the R1. The whole response is
               * assembled in one go once the data is in hand; see
               * serve_block() and block_pending in the header for why the
               * ordering has to be structural rather than timed. */
        e->pending_block = arg;
        e->block_pending = true;
        break;

    case 55:  /* APP_CMD — next command is an ACMD */
        e->acmd_pending = true;
        respond_r1(e, current_r1(e));
        break;

    case 58:  /* READ_OCR. rosco tests (byte0 & 0xC0) == 0xC0 to detect SDHC:
               * bit 31 = power-up complete, bit 30 = CCS (high capacity). */
        respond_r1_plus4(e, current_r1(e), 0xC0, 0xFF, 0x80, 0x00);
        break;

    case 59:  /* CRC_ON_OFF — rosco disables CRC at the end of init. We never
               * check CRCs, so this is a no-op that just needs an R1. */
        respond_r1(e, current_r1(e));
        break;

    case 24:  /* WRITE_BLOCK (Beavix). Block-addressed, as for CMD17.
               * Silent when no writer is set, like any unimplemented command:
               * the host sees no R1 and treats the card as read only. */
        if (e->write_block == NULL) {
            e->stat_unknown_cmds++;
            break;
        }
        if (e->idle) {
            respond_r1(e, current_r1(e));
            break;
        }
        if (arg >= e->num_blocks) {
            e->stat_write_errors++;
            respond_r1(e, SD_R1_ADDRESS_ERROR);
            break;
        }
        respond_r1(e, SD_R1_READY);
        e->wr_block = arg;
        e->wr_count = 0;
        e->wr_state = SD_EMU_WR_TOKEN;
        break;

    case 12:  /* STOP_TRANSMISSION — not used by bbsd.c, answered for safety */
        respond_r1(e, current_r1(e));
        break;

    default:
        /*
         * Deliberately queue NOTHING for a command we do not implement.
         *
         * A real card answers with an illegal-command R1, but a real card also
         * only ever sees real commands. Our framing is a heuristic — any byte
         * matching 01xxxxxx starts a frame — so line noise on MOSI produces
         * spurious commands, and answering them injects a junk byte into the
         * middle of data the host is reading. Measured on rosco hardware: 96 of
         * 140 parsed commands were spurious, and the reads they corrupted were
         * why no block ever completed.
         *
         * Staying silent makes a spurious frame harmless: MISO keeps reading
         * 0xFF, which is what the host polls through anyway. rosco never sends
         * a command outside the set handled above, so nothing legitimate is
         * lost.
         */
        e->stat_unknown_cmds++;
        break;
    }
}

void sd_emu_service(sd_emu_t *e) {
    if (e->wr_state == SD_EMU_WR_PENDING) {
        /* The host is polling and sees 0xFF until the answer is queued. */
        bool ok = e->write_block(e->wr_block, block_buf, e->write_ctx);
        if (ok) {
            e->stat_blocks_written++;
        } else {
            e->stat_write_errors++;
        }
        e->wr_state = SD_EMU_WR_NONE;
        txq_push(e, ok ? SD_DATA_ACCEPTED : SD_DATA_WRITE_ERROR);
        return;
    }
    if (!e->block_pending) {
        return;
    }
    e->block_pending = false;
    serve_block(e, e->pending_block);
}

/* ------------------------------------------------------------------ public */

void sd_emu_init(sd_emu_t *e, sd_emu_read_block_fn read_block, void *ctx,
                 uint32_t num_blocks) {
    memset(e, 0, sizeof(*e));
    e->read_block = read_block;
    e->read_ctx   = ctx;
    e->idle       = true;

    /* Round down to the 512KB granularity a CSD v2 can express. Any tail
     * beyond that is simply never served, which is the safe direction: the
     * capacity we advertise is then always one we can honour. An image under
     * 512KB rounds to zero and every read fails cleanly with an error token —
     * a diagnosable "empty card" rather than a card that lies about its size.
     * sd_image_open() rejects such images before we ever get here. */
    e->num_blocks = (num_blocks / 1024u) * 1024u;
}

void sd_emu_set_writer(sd_emu_t *e, sd_emu_write_block_fn fn, void *ctx) {
    e->write_block = fn;
    e->write_ctx   = ctx;
}

void sd_emu_reset_stats(sd_emu_t *e) {
    e->stat_commands     = 0;
    e->stat_blocks_read  = 0;
    e->stat_read_errors  = 0;
    e->stat_blocks_written = 0;
    e->stat_write_errors = 0;
    e->stat_unknown_cmds = 0;
    e->stat_bad_endbit   = 0;
    e->stat_byte_addressed = 0;
    e->stat_last_cmd     = 0;
    memset(e->stat_cmd_count, 0, sizeof(e->stat_cmd_count));
    e->frame_log_count = 0;
    e->frame_log_next  = 0;
    e->lba_log_count     = 0;
    e->lba_log_next      = 0;
}

void sd_emu_cs_assert(sd_emu_t *e) {
    /* Only framing resets. Whether the card has completed ACMD41 must survive:
     * rosco raises and drops CS repeatedly across a single init sequence.
     * The transport also calls this when receive bytes were lost, so a block
     * being received is abandoned too (a complete one still gets written):
     * the host gets no data response and its write fails visibly. */
    e->cmd_len = 0;
    if (e->wr_state != SD_EMU_WR_PENDING) {
        e->wr_state = SD_EMU_WR_NONE;
    }
}

void sd_emu_cs_deassert(sd_emu_t *e) {
    e->cmd_len = 0;
    e->block_pending = false;   /* the host abandoned the read */
    e->wr_state = SD_EMU_WR_NONE;   /* ... or the write */
    txq_reset(e);
    /* acmd_pending deliberately survives. rosco's raw_sd_acommand() calls
     * raw_sd_command(55) then raw_sd_command(41), and each of those asserts CS
     * independently — dropping the flag here would break every ACMD41. */
}

void sd_emu_rx_byte(sd_emu_t *e, uint8_t b) {
    /*
     * A block being written: these bytes are data, not commands.
     */
    switch (e->wr_state) {
    case SD_EMU_WR_TOKEN:
        if (b == SD_TOKEN_BLOCK_START) {
            e->wr_state = SD_EMU_WR_DATA;
            e->wr_count = 0;
            return;
        }
        if ((b & 0xC0) != 0x40) {
            return;          /* 0xFF/0x00 filler while the host reads R1 */
        }
        e->wr_state = SD_EMU_WR_NONE;   /* the host gave up: a new command */
        break;
    case SD_EMU_WR_DATA:
        if (e->wr_count < 512) {
            block_buf[e->wr_count] = b;
        }
        if (++e->wr_count == 514) {      /* + 2 CRC bytes, not checked */
            e->wr_state = SD_EMU_WR_PENDING;
        }
        return;
    case SD_EMU_WR_PENDING:
        return;              /* the host is polling for the data response */
    default:
        break;
    }

    /*
     * Ignore the receive line entirely while a response is still going out.
     *
     * The host is clocking to READ during a payload and never sends a command
     * there, so anything that looks like one is a misframe. Acting on it would
     * splice a reply into the middle of the data the host is reading, and since
     * the host checks no CRC it would accept the result as a valid sector.
     */
    if (sd_emu_tx_pending(e) || e->block_pending) {
        return;
    }

    if (e->cmd_len == 0) {
        /* Not in a command yet. A command byte always has bits 7:6 == 01;
         * a host that is merely clocking to read leaves MOSI static at 0x00 or
         * 0xFF, neither of which can match. See the header comment. */
        if ((b & 0xC0) != 0x40) {
            return;
        }
        e->cmd[0]  = b;
        e->cmd_len = 1;
        return;
    }

    e->cmd[e->cmd_len++] = b;

    if (e->cmd_len == 6) {
        e->cmd_len = 0;

        /*
         * Record every frame's raw bytes, not just unimplemented ones.
         *
         * Implementing CMD10 — which turned out to be a phantom — had the side
         * effect of hiding the very evidence needed here: frames decoding as
         * CMD10 stopped being "unknown" and so stopped being logged. When every
         * command on the wire decoded as CMD10 and rosco was demonstrably
         * sending CMD0, there was nothing left to inspect.
         */
        log_frame(e);

        /*
         * Every SD command frame ends with the end bit set: the final byte is
         * CRC7 << 1 | 1. rosco sends 0x95 for CMD0, 0x87 for CMD8 and 0xFF
         * otherwise, all odd. Rejecting even final bytes throws out roughly
         * half of all noise-generated frames for the cost of one test, and
         * cannot reject a well-formed command.
         */
        if ((e->cmd[5] & 0x01) == 0) {
            e->stat_bad_endbit++;
            return;
        }

        /* The CRC byte (cmd[5]) is not checked: rosco sends a correct CRC only
         * for CMD0 and CMD8 and 0xFF otherwise, then disables CRC entirely
         * with CMD59. There is nothing to validate against. */
        execute_command(e);
    }
}
