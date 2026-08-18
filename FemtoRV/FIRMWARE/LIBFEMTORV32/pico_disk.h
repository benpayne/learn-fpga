#ifndef PICO_DISK_H
#define PICO_DISK_H

#include <stdint.h>

// Directory entry structure (matches Pico side)
typedef struct {
    char     name[24];
    uint32_t size;
    uint32_t flags;
} pico_dirent_t;

#define PICO_DIR_FLAG_IS_DIR  (1 << 0)

// Open a file on the Pico virtual disk
// path: full path including /vdisk/ prefix (e.g., "/vdisk/bin/hello.bin")
// Returns file size in bytes, or -1 on error
int32_t pico_open(const char *path);

// Read data from the currently open file
// dest: destination buffer in SDRAM
// offset: byte offset into file
// length: max bytes to read
// Returns actual bytes read, or -1 on error
int32_t pico_read(void *dest, uint32_t offset, uint32_t length);

// Close the currently open file
void pico_close(void);

// List directory contents
// path: directory path (e.g., "/vdisk/bin/")
// entries: array to fill with directory entries
// max_entries: size of entries array (max 4 per call due to buffer size)
// offset: skip this many entries (for pagination)
// Returns number of entries filled, or -1 on error
int pico_readdir(const char *path, pico_dirent_t *entries, int max_entries, int offset);

// Get file size without opening
// Returns file size or -1 if not found
int32_t pico_stat(const char *path);

// Check if the Pico virtual disk is available
// Returns 1 if Pico is connected, 0 if not
int pico_disk_available(void);

#endif
