# Mailbox Protocol Contract (CPU ↔ Pico via Shared BRAM)

**Version**: 1.0
**Transport**: Shared BRAM at CPU address 0x100000

This protocol defines how the FPGA CPU and Pico communicate at the application level. Both sides read/write a fixed-layout structure in shared BRAM. Synchronization uses the cmd_irq pin (CPU→Pico) and status polling (Pico→CPU).

## Mailbox Layout

| Offset | Size | Name | Owner | Description |
|--------|------|------|-------|-------------|
| 0x000 | 4 | cmd_opcode | CPU | Command to execute |
| 0x004 | 4 | cmd_status | Pico | IDLE=0, BUSY=1, DONE=2, ERROR=0xFF |
| 0x008 | 64 | cmd_filename | CPU | Null-terminated path (max 63 chars) |
| 0x048 | 4 | cmd_offset | CPU | File offset for chunked reads |
| 0x04C | 4 | cmd_length | CPU | Requested transfer length |
| 0x050 | 4 | file_size | Pico | Total file size (set on OPEN) |
| 0x054 | 4 | actual_length | Pico | Bytes actually transferred |
| 0x058 | 4 | error_code | Pico | 0=none, 1=not_found, 2=io_error, 3=no_sd |
| 0x05C | 4 | flags | Both | Bit 0: EOF reached |
| 0x080 | 128 | dir_entry_buf | Pico | Directory entries (4 x 32 bytes) |
| 0x100 | 31488 | data_buffer | Both | File data payload |

## Commands

### CMD_OPEN (0x01)

CPU writes filename to `cmd_filename`, sets `cmd_opcode = 0x01`, pulses cmd_irq.
Pico opens the file, writes `file_size`, sets `cmd_status = DONE` or `ERROR`.

Path prefix routing:
- `/vdisk/...` → Pico SD card
- `/sd/...` → Pico forwards to FPGA SD card (future, initially ERROR)

### CMD_READ (0x02)

CPU writes `cmd_offset` and `cmd_length`, sets `cmd_opcode = 0x02`, pulses cmd_irq.
Pico reads data from the currently open file, writes to `data_buffer`, sets `actual_length` and `flags.EOF`, sets `cmd_status = DONE`.

Maximum `cmd_length`: 31488 bytes (data_buffer size).

### CMD_WRITE (0x03)

CPU writes data to `data_buffer`, sets `cmd_offset`, `cmd_length`, `cmd_opcode = 0x03`, pulses cmd_irq.
Pico writes data from `data_buffer` to the currently open file. Sets `actual_length`, `cmd_status = DONE`.

*Note: Write support is out of scope for initial implementation.*

### CMD_CLOSE (0x04)

CPU sets `cmd_opcode = 0x04`, pulses cmd_irq.
Pico closes the current file, sets `cmd_status = DONE`.

### CMD_DIR (0x05)

CPU writes path to `cmd_filename`, sets `cmd_offset` (entry offset for pagination), `cmd_opcode = 0x05`, pulses cmd_irq.
Pico writes directory entries to `dir_entry_buf`, sets `actual_length` = number of entries returned, `flags.EOF` if no more entries. Sets `cmd_status = DONE`.

Each directory entry is 32 bytes: 24-byte null-terminated name + 4-byte size + 4-byte flags (bit 0 = is_directory).

### CMD_STAT (0x06)

CPU writes filename to `cmd_filename`, sets `cmd_opcode = 0x06`, pulses cmd_irq.
Pico checks if file exists, writes `file_size`, sets `cmd_status = DONE` or `ERROR`.

### CMD_BOOT_LOAD (0x10)

Pico-initiated (during boot, before CPU is running). Pico writes firmware data to `data_buffer`, sets `file_size` (total), `actual_length` (this chunk), `cmd_status = DONE`.
Boot stub copies `data_buffer` to SDRAM, sets `cmd_status = IDLE`, pulses cmd_irq for next chunk.

## Handshake Protocol

```
CPU                          Pico
 │                             │
 ├─ Write cmd_filename ──────► │
 ├─ Write cmd_opcode ────────► │
 ├─ Pulse cmd_irq ───────────► │  (GPIO pin, active-high pulse)
 │                             ├─ Read mailbox via SPI READ_BRAM
 │                             ├─ Set cmd_status = BUSY
 │                             ├─ Execute command
 │                             ├─ Write results to mailbox
 │                             ├─ Set cmd_status = DONE
 │  Poll cmd_status ◄──────── │
 ├─ Read results ◄──────────── │
 │                             │
```

## Error Codes

| Code | Name | Description |
|------|------|-------------|
| 0 | ERR_NONE | No error |
| 1 | ERR_NOT_FOUND | File or directory not found |
| 2 | ERR_IO | SD card I/O error |
| 3 | ERR_NO_SD | SD card not inserted |
| 4 | ERR_NO_FILE_OPEN | CMD_READ/WRITE without prior CMD_OPEN |
| 5 | ERR_INVALID_CMD | Unknown command opcode |
