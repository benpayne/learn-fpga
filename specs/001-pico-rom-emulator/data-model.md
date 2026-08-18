# Data Model: Pico W ROM Emulator + Virtual Disk

**Date**: 2026-04-18
**Feature**: 001-pico-rom-emulator

## Entities

### 1. Shared BRAM (32KB, dual-port)

Memory-mapped at CPU address `0x100000 - 0x107FFF`. Contains mailbox + data buffer.

**FPGA address decode**: `mem_address[23:22] == 2'b00 && mem_address[20] == 1`

| Field | Offset | Size | Writer | Description |
|-------|--------|------|--------|-------------|
| cmd_opcode | 0x000 | 4B | CPU | Command opcode (see Mailbox Commands) |
| cmd_status | 0x004 | 4B | Pico | Status: IDLE(0x00), BUSY(0x01), DONE(0x02), ERROR(0xFF) |
| cmd_filename | 0x008 | 64B | CPU | Null-terminated path (e.g., `/vdisk/bin/hello.bin`) |
| cmd_offset | 0x048 | 4B | CPU | File read/write offset for chunked transfers |
| cmd_length | 0x04C | 4B | CPU | Requested transfer length in bytes |
| file_size | 0x050 | 4B | Pico | Total size of opened file |
| actual_length | 0x054 | 4B | Pico | Bytes actually transferred in this chunk |
| error_code | 0x058 | 4B | Pico | Error detail (0=none, 1=not found, 2=IO error, 3=no SD) |
| flags | 0x05C | 4B | Both | Bit 0: EOF reached |
| reserved | 0x060 | 32B | -- | Future expansion |
| dir_entry_buf | 0x080 | 128B | Pico | Directory listing results (array of dir_entry) |
| data_buffer | 0x100 | 31488B | Both | File data payload (~31KB) |

### 2. Mailbox Commands

| Opcode | Name | CPU Provides | Pico Returns |
|--------|------|-------------|--------------|
| 0x01 | CMD_OPEN | filename | file_size, status |
| 0x02 | CMD_READ | offset, length | data_buffer, actual_length, status |
| 0x03 | CMD_WRITE | offset, length, data_buffer | actual_length, status |
| 0x04 | CMD_CLOSE | -- | status |
| 0x05 | CMD_DIR | filename (path) | dir_entry_buf, status |
| 0x06 | CMD_STAT | filename | file_size, status |
| 0x10 | CMD_BOOT_LOAD | -- (Pico-initiated) | data_buffer, file_size, actual_length |

### 3. Directory Entry (in dir_entry_buf)

| Field | Size | Description |
|-------|------|-------------|
| name | 24B | Null-terminated filename |
| size | 4B | File size in bytes |
| flags | 4B | Bit 0: is_directory |

Up to 4 entries fit in the 128-byte dir_entry_buf (32 bytes each). For directories with more entries, the CPU issues repeated CMD_DIR with an offset.

### 4. SPI Protocol Commands (Pico ↔ FPGA hardware)

| Opcode | Name | Payload (Pico→FPGA) | Response (FPGA→Pico) |
|--------|------|---------------------|---------------------|
| 0x01 | PING | -- | 0xA5 |
| 0x02 | WRITE_BRAM | addr_hi, addr_lo, data[N] | -- |
| 0x03 | READ_BRAM | addr_hi, addr_lo, len_hi, len_lo | data[N] |
| 0x04 | STATUS | -- | status[4] |

SPI Mode 0, 10MHz, MSB-first, little-endian word packing.

### 5. IO Register (CPU ↔ SPI Slave, at IO address bit 9)

**Read register (IO_IN)**:

| Bit | Name | Description |
|-----|------|-------------|
| 0 | ready_status | READY pin state |
| 1 | pico_connected | Pico responding to PING |

**Write register (IO_OUT)**:

| Bit | Name | Description |
|-----|------|-------------|
| 0 | ready_set | Drive READY pin high |
| 1 | cmd_irq_trigger | Pulse CMD_IRQ pin to Pico |

### 6. Pico SD Card Layout (FAT32)

```
/wifi.cfg                WiFi credentials (SSID, password)
/firmware/current.bin    Active firmware image (loaded at boot)
/firmware/backup.bin     Previous firmware (rollback slot)
/bin/                    User programs (CPU accesses via /vdisk/bin/)
/data/                   Data files (CPU accesses via /vdisk/data/)
```

### 7. WiFi Config File (`wifi.cfg`)

Plain text, one key=value per line:

```
ssid=MyNetwork
password=MyPassword
hostname=pico-rom
```

## State Transitions

### Boot Stub State Machine

```
POWER_ON → WAIT_PICO → [timeout] → FALLBACK_SD → SD_BOOT / HALT
                      → [done]   → COPY_CHUNKS → JUMP_SDRAM
```

### Mailbox Protocol State Machine

```
IDLE → CPU writes cmd_opcode, pulses cmd_irq
     → BUSY (Pico processing)
     → DONE (data ready) / ERROR (failed)
     → CPU reads result, writes next command or IDLE
```

### Pico Boot Sequence

```
INIT → ASSERT_RESET → LOAD_FW_FROM_SD → SPI_WRITE_BRAM (chunked)
     → RELEASE_RESET → WAIT_READY → FILE_SERVER_LOOP
```

## Relationships

```
Pico SD Card ──stores──► Firmware Images
Pico SD Card ──stores──► User Files
Pico SD Card ──stores──► WiFi Config

Pico SPI0 ──writes/reads──► Shared BRAM (Port B)
CPU Memory Bus ──writes/reads──► Shared BRAM (Port A)

Shared BRAM ──contains──► Mailbox (command/status)
Shared BRAM ──contains──► Data Buffer (file payload)

Boot Stub ──reads──► Shared BRAM (mailbox + data)
Boot Stub ──writes──► SDRAM (firmware destination)

SPI Slave ──deserializes──► SPI pins → Shared BRAM Port B
SPI Slave ──provides──► IO Register → CPU

File Server ──reads──► Pico SD Card
File Server ──reads/writes──► Shared BRAM (via SPI)
Web Server ──writes──► Pico SD Card (file uploads)
Web Server ──triggers──► Boot Manager (reset commands)
```
