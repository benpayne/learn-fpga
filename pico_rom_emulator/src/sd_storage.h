#ifndef SD_STORAGE_H
#define SD_STORAGE_H

#include <stdint.h>
#include <stdbool.h>

// Initialize SD card on SPI1
// Returns true on success
bool sd_init(void);

// Check if SD card is present and initialized
bool sd_is_present(void);

// Read a file into buffer
// path: full path on SD card (e.g., "/firmware/current.bin")
// buf: destination buffer
// offset: byte offset into file
// len: max bytes to read
// Returns actual bytes read, or -1 on error
int32_t sd_read_file(const char *path, uint8_t *buf, uint32_t offset, uint32_t len);

// Get file size
// Returns file size in bytes, or -1 if not found
int32_t sd_file_size(const char *path);

// Read WiFi config from /wifi.cfg
// Fills ssid, password, hostname buffers (max 64 chars each)
// Returns true on success
bool sd_read_wifi_config(char *ssid, char *password, char *hostname);

// List directory entries
// path: directory path
// names: array of name buffers (each 24 bytes)
// sizes: array of file sizes
// is_dir: array of directory flags
// max_entries: maximum entries to return
// offset: skip this many entries (for pagination)
// Returns number of entries found
int sd_list_dir(const char *path, char names[][24], uint32_t *sizes,
                bool *is_dir, int max_entries, int offset);

// Check if a file exists
bool sd_file_exists(const char *path);

// --- Write API (for firmware upload) ---

// Open a file for writing (creates or truncates)
// Returns 0 on success, -1 on error
int32_t sd_write_file_start(const char *path);

// Write a chunk of data to the currently open write file
// Returns bytes written, or -1 on error
int32_t sd_write_file_chunk(const uint8_t *data, uint32_t len);

// Close the current write file
// Returns 0 on success, -1 on error
int32_t sd_write_file_finish(void);

// Rename a file
bool sd_rename_file(const char *old_path, const char *new_path);

// Delete a file
bool sd_delete_file(const char *path);

// Print a diagnostic listing of a directory to stdout (USB serial).
// Useful at boot to verify the SD card is working. Prints each entry with
// size and type (FILE/DIR). Path defaults to "/" if NULL.
void sd_print_dir(const char *path);

#endif
