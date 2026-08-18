#include "serial_bridge.h"
#include "hardware/uart.h"
#include "hardware/gpio.h"
#include <string.h>

#define UART_PORT   uart0
#define UART_BAUD   115200
#define PIN_UART_RX 0       // GP0 — tapped to FPGA TXD (J17) via 1K resistor

// Circular buffer for received serial data
#define SERIAL_BUF_SIZE 4096
static uint8_t serial_buf[SERIAL_BUF_SIZE];
static volatile int buf_head = 0;  // Write position
static volatile int buf_tail = 0;  // Read position

void serial_bridge_init(void) {
    uart_init(UART_PORT, UART_BAUD);
    gpio_set_function(PIN_UART_RX, GPIO_FUNC_UART);
    // We only use RX — TX pin is not configured
    // The FPGA's TXD is tapped via a 1K resistor to GP0
    uart_set_hw_flow(UART_PORT, false, false);
    uart_set_format(UART_PORT, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(UART_PORT, true);
}

void serial_bridge_poll(void) {
    while (uart_is_readable(UART_PORT)) {
        uint8_t ch = uart_getc(UART_PORT);
        int next_head = (buf_head + 1) % SERIAL_BUF_SIZE;
        if (next_head != buf_tail) {  // Don't overflow
            serial_buf[buf_head] = ch;
            buf_head = next_head;
        }
        // If buffer full, drop the byte (oldest data preserved)
    }
}

int serial_bridge_read(uint8_t *buf, int max_len) {
    int count = 0;
    while (buf_tail != buf_head && count < max_len) {
        buf[count++] = serial_buf[buf_tail];
        buf_tail = (buf_tail + 1) % SERIAL_BUF_SIZE;
    }
    return count;
}

int serial_bridge_available(void) {
    int avail = buf_head - buf_tail;
    if (avail < 0) avail += SERIAL_BUF_SIZE;
    return avail;
}
