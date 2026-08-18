/*
 * SPI Boot Stub for FemtoRV / Colorlight i5
 *
 * Minimal boot firmware for 4KB BRAM. Signals READY to an external
 * SPI master, receives a program via shared BRAM mailbox, copies it
 * to SDRAM, and jumps to it.
 *
 * No library dependencies -- uses only direct memory-mapped IO.
 */

#include <stdint.h>

/* ---- IO definitions ---- */
#define IO_BASE       0x400000
#define IO_LEDS       (1 << 0)
#define IO_SPI_LOADER (1 << 9)

#define IO_OUT(offset, val) (*(volatile uint32_t*)(IO_BASE + (offset)) = (val))
#define IO_IN(offset)       (*(volatile uint32_t*)(IO_BASE + (offset)))

/* ---- Shared BRAM mailbox layout ---- */
#define SHARED_BRAM   0x100000

/* Mailbox at offset 0x000 */
#define MBOX_STATUS   (*(volatile uint32_t*)(SHARED_BRAM + 0x000))
#define MBOX_FILESIZE (*(volatile uint32_t*)(SHARED_BRAM + 0x050))
#define MBOX_LENGTH   (*(volatile uint32_t*)(SHARED_BRAM + 0x054))
#define MBOX_FLAGS    (*(volatile uint32_t*)(SHARED_BRAM + 0x05C))

/* Data buffer at offset 0x100 */
#define DATA_BUFFER   ((volatile uint32_t*)(SHARED_BRAM + 0x100))

/* Mailbox status values */
#define STATUS_IDLE   0
#define STATUS_DONE   2

/* Flags */
#define FLAG_EOF      (1 << 0)

/* SDRAM load address */
#define SDRAM_BASE    0x800000

/* Timeout: ~3 seconds at 25 MHz (rough estimate, loop is several cycles) */
#define TIMEOUT_ITERS 15000000

/* ---- helpers ---- */

static void led_set(uint32_t pattern) {
    /* LEDs are active-low on Colorlight i5 */
    IO_OUT(IO_LEDS, ~pattern);
}

static void blink_halt(void) {
    for (;;) {
        led_set(0xFF);
        for (volatile int i = 0; i < 2000000; i++);
        led_set(0x00);
        for (volatile int i = 0; i < 2000000; i++);
    }
}

/* ---- main ---- */

void boot_main(void) {
    uint32_t *dest = (uint32_t *)SDRAM_BASE;

    /* Signal READY to external SPI master */
    IO_OUT(IO_SPI_LOADER, 1);

    for (;;) {
        /* Wait for STATUS_DONE with timeout */
        uint32_t count = 0;
        while (MBOX_STATUS != STATUS_DONE) {
            if (++count >= TIMEOUT_ITERS) {
                /* Timeout -- blink LEDs and halt */
                blink_halt();
            }
        }

        /* Read chunk metadata */
        uint32_t length = MBOX_LENGTH;       /* bytes in this chunk */
        uint32_t flags  = MBOX_FLAGS;

        /* Copy data buffer to SDRAM, word by word */
        uint32_t words = (length + 3) >> 2;  /* round up to words */
        volatile uint32_t *src = DATA_BUFFER;
        for (uint32_t i = 0; i < words; i++) {
            dest[i] = src[i];
        }
        dest += words;

        /* Check for end of file */
        if (flags & FLAG_EOF) {
            break;
        }

        /* More chunks to come: reset status and pulse CMD_IRQ */
        MBOX_STATUS = STATUS_IDLE;
        IO_OUT(IO_SPI_LOADER, 1 << 1);  /* pulse CMD_IRQ */
        IO_OUT(IO_SPI_LOADER, 1);        /* back to READY only */
    }

    /* Jump to loaded program */
    led_set(0x00);
    ((void (*)(void))SDRAM_BASE)();
}
