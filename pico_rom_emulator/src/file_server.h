#ifndef FILE_SERVER_H
#define FILE_SERVER_H

// Main file server loop — runs forever on core 1 after boot
// Polls CMD_IRQ pin (GP22) for rising edge
// On command: reads mailbox via SPI, dispatches, writes results back
void file_server_loop(void);

#endif
