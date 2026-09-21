#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include <stdbool.h>

// Initialize WiFi and start HTTP server on port 80
// Reads wifi.cfg from SD card for credentials
// Returns true on successful WiFi connection
/* Credentials are passed in rather than read from the SD card here: FatFs is
 * built with FF_FS_REENTRANT = 0 and core1 owns the card. See main.c. */
bool web_server_init(const char *ssid, const char *password,
                     const char *hostname);

// Poll function -- must be called repeatedly from core 0 main loop
// Handles CYW43 WiFi maintenance and HTTP request processing
void web_server_poll(void);

// Check if WiFi is connected
bool web_server_wifi_connected(void);

// Get WiFi RSSI (signal strength)
int web_server_get_rssi(void);

// Inter-core command sent via multicore FIFO to core 1
#define CORE1_CMD_RESET  1

#endif // WEB_SERVER_H
