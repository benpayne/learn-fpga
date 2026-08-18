#ifndef SERIAL_BRIDGE_H
#define SERIAL_BRIDGE_H

#include <stdint.h>

// Initialize UART0 RX on GP0 at 115200 baud for serial snoop
void serial_bridge_init(void);

// Poll for new UART data — call from core0 main loop
void serial_bridge_poll(void);

// Read buffered serial data
// buf: destination buffer
// max_len: maximum bytes to read
// Returns actual bytes copied (0 if no data available)
int serial_bridge_read(uint8_t *buf, int max_len);

// Get number of bytes available in buffer
int serial_bridge_available(void);

#endif
