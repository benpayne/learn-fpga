/*
 * sd_emu.h — SD card (SPI mode) device-side state machine.
 *
 * Target host: rosco_m68k r1.23, MC68901 MFP, bit-banged SPI mode 0.
 * See specs/006-rosco-sd-emulator/research.md for how every constant here
 * was derived from rosco's own bbsd.c / mfp_gpio_spi.h.
 *
 * Deliberately free of any Pico SDK dependency: this is pure C so the
 * protocol logic can be exercised on a host with tools/sd_emu_test before it
 * ever meets real hardware. All transport lives in sd_slave.c.
 *
 * Model: bytes arrive one at a time from the wire (sd_emu_rx_byte) and the
 * emulator queues bytes to send back (sd_emu_tx_pop). When nothing is queued
 * the transport drives 0xFF, which is what an SD card does when idle or busy
 * and exactly what rosco polls for.
 */

#ifndef SD_EMU_H
#define SD_EMU_H

#include <stdbool.h>
#include <stdint.h>

/* Block reads are served through this callback so the backing store can be
 * the Pico's own SD card, a RAM image, or flash, without sd_emu.c caring.
 * Must fill 512 bytes. Return false for a read error (we then fail the
 * command rather than serve stale data). */
typedef bool (*sd_emu_read_block_fn)(uint32_t block, uint8_t *dst, void *ctx);
typedef bool (*sd_emu_write_block_fn)(uint32_t block, const uint8_t *src,
                                      void *ctx);

/* Where a CMD24 (WRITE_BLOCK) is: see sd_emu_rx_byte() and sd_emu_service(). */
typedef enum {
    SD_EMU_WR_NONE = 0,
    SD_EMU_WR_TOKEN,     /* R1 sent; waiting for the 0xFE start token        */
    SD_EMU_WR_DATA,      /* collecting 512 data bytes + 2 CRC bytes           */
    SD_EMU_WR_PENDING,   /* block complete; sd_emu_service() writes it        */
} sd_emu_wr_state_t;

/* Response bytes queued for the host. The largest single response is a data
 * block: token + 512 + 2 CRC = 515. Rounded up, with room for an R1 or two
 * still draining ahead of it. */
#define SD_EMU_TXQ_SIZE 640

typedef struct {
    /* --- backing store --- */
    sd_emu_read_block_fn read_block;
    void               *read_ctx;
    uint32_t            num_blocks;    /* capacity of the image, in 512B blocks */
    sd_emu_write_block_fn write_block; /* NULL: read only, CMD24 unanswered */
    void               *write_ctx;

    /* --- card state --- */
    bool     idle;          /* true until ACMD41 completes, mirrors R1 bit 0 */
    bool     acmd_pending;  /* previous command was CMD55 */

    /*
     * Deferred block fetch.
     *
     * CMD17 used to queue R1 and then read the backing store synchronously,
     * inside the transport's receive-drain step. The transport only tops up the
     * hardware FIFO afterwards, so the R1 sat in a software queue for the whole
     * ~1ms read while the host clocked filler. That matters because the host
     * skips 0xFE as "busy" when polling for R1 (it tests bit 7, not == 0xFF), so
     * if the first byte it catches is the data token it discards it, takes the
     * first DATA byte as the R1 instead, and then aborts on the byte after that.
     * For block 0 — an MBR starting with zeroes — that reads as 0x00 and the
     * read is abandoned.
     *
     * So the R1 is queued and the fetch deferred: the transport pushes R1 to the
     * FIFO first, then calls sd_emu_service() to do the read.
     */
    bool     block_pending;
    uint32_t pending_block;

    /*
     * Block write (CMD24). The data arrives on MOSI, so command framing is off
     * until the block is complete: file data is full of 01xxxxxx bytes.
     *
     * The data response is NOT sent straight after the CRC as a real card
     * does. The write to the backing store takes milliseconds, so MISO stays
     * at 0xFF (idle) until it has finished and only then carries the data
     * response (0x05 accepted, 0x0D write error), followed by 0xFF (not busy).
     * A host must therefore poll for the data response, skipping 0xFF; Beavix
     * does. That is harmless with a real card, whose first byte is the answer.
     */
    sd_emu_wr_state_t wr_state;
    uint32_t wr_block;
    uint16_t wr_count;      /* bytes of the data packet received so far */

    /* --- command framing --- */
    uint8_t  cmd[6];
    uint8_t  cmd_len;       /* 0 = not currently collecting a command */

    /* --- response queue --- */
    uint8_t  txq[SD_EMU_TXQ_SIZE];
    uint16_t txq_head;      /* next byte out */
    uint16_t txq_tail;      /* next free slot */

    /* --- diagnostics, cheap and worth having on hardware --- */
    uint32_t stat_commands;
    uint32_t stat_blocks_read;
    uint32_t stat_read_errors;
    uint32_t stat_blocks_written;
    uint32_t stat_write_errors;
    uint32_t stat_unknown_cmds;
    uint32_t stat_bad_endbit;      /* frames rejected: end bit not set */
    uint32_t stat_byte_addressed;  /* CMD17 args that look like byte offsets */
    uint8_t  stat_last_cmd;

    /* Per-index command histogram. With a heuristic framing rule, knowing
     * WHICH indices arrive is the difference between diagnosing and guessing. */
    uint16_t stat_cmd_count[64];

    /*
     * Raw bytes of recent frames whose index is not implemented.
     *
     * The histogram was still not enough: it reported CMD10 four times, which
     * looked like a real request for the CID, but CMD10 appears nowhere in
     * rosco's drivers. Only the actual bytes can distinguish a genuine command
     * from data that happened to frame. Keeps the most recent frames; 6 bytes
     * each, oldest overwritten.
     */
#define SD_EMU_FRAME_LOG 8
    uint8_t  frame_log[SD_EMU_FRAME_LOG][6];
    uint8_t  frame_log_count;   /* frames stored, capped at the array size */
    uint8_t  frame_log_next;    /* write cursor */

    /* Block numbers the host has asked for, in order. Which LBAs a host reads
     * says what it was looking for and whether it found it — a boot sector, a
     * FAT sector and a root-directory sector look completely different. */
#define SD_EMU_LBA_LOG 24
    uint32_t lba_log[SD_EMU_LBA_LOG];
    uint8_t  lba_log_count;
    uint8_t  lba_log_next;
} sd_emu_t;

/* Set up the emulator over an image of num_blocks 512-byte blocks. */
void sd_emu_init(sd_emu_t *e, sd_emu_read_block_fn read_block, void *ctx,
                 uint32_t num_blocks);

/* Zero the diagnostic counters and logs without disturbing card state. Used
 * before resetting the host so a capture covers exactly one boot. */
/* Accept writes (CMD24) through fn. Without it the card stays read only. */
void sd_emu_set_writer(sd_emu_t *e, sd_emu_write_block_fn fn, void *ctx);

void sd_emu_reset_stats(sd_emu_t *e);

/* Chip select went low: a transaction is starting. Card state (idle/ready)
 * survives this; only per-transaction framing is cleared. */
void sd_emu_cs_assert(sd_emu_t *e);

/* Chip select went high: the host abandoned whatever was in flight. Drops any
 * queued response — rosco deasserts CS the moment it has what it wanted, and
 * anything still queued is stale by definition. */
void sd_emu_cs_deassert(sd_emu_t *e);

/* One byte clocked in from the host, CS low. */
void sd_emu_rx_byte(sd_emu_t *e, uint8_t b);

/*
 * Perform any deferred work — currently a pending CMD17 fetch. Call from the
 * transport loop AFTER topping up the outgoing FIFO, so the R1 is already on
 * its way before the backing store is touched. May block for the duration of a
 * read.
 */
void sd_emu_service(sd_emu_t *e);

/* Next byte to clock out, or 0xFF when nothing is queued. */
uint8_t sd_emu_tx_pop(sd_emu_t *e);

/* True if a response byte is waiting. The transport can use this to decide
 * whether to bother topping up a hardware FIFO. */
bool sd_emu_tx_pending(const sd_emu_t *e);

/* ---- SD protocol constants, as rosco's bbsd.c expects them ---- */

#define SD_R1_READY            0x00
#define SD_R1_IDLE             0x01
#define SD_R1_ILLEGAL_COMMAND  0x04
#define SD_R1_ADDRESS_ERROR    0x20
#define SD_DATA_ACCEPTED       0x05   /* data response: xxx0 010 1 */
#define SD_DATA_WRITE_ERROR    0x0D   /* data response: xxx0 110 1 */
#define SD_TOKEN_BLOCK_START   0xFE
#define SD_IDLE_BYTE           0xFF

#endif /* SD_EMU_H */
