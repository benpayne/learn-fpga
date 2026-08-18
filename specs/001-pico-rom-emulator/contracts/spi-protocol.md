# SPI Protocol Contract (Pico ↔ FPGA Hardware)

**Version**: 1.0
**Transport**: SPI Mode 0 (CPOL=0, CPHA=0), 10 MHz, MSB-first

This protocol operates between the Pico W SPI master and the FPGA SPI slave hardware. It is a raw memory access protocol -- all higher-level semantics (file operations) are encoded in the shared BRAM mailbox, not in SPI commands.

## Frame Format

Every SPI transaction begins with a 1-byte opcode, followed by command-specific payload.

### 0x01 - PING

**Request**: `[0x01]`
**Response**: `[0xA5]` (simultaneous with dummy byte from master)

Used to verify connectivity. The FPGA responds with 0xA5 on MISO during the byte following the opcode.

### 0x02 - WRITE_BRAM

**Request**: `[0x02] [addr_hi] [addr_lo] [data_0] [data_1] ... [data_N-1]`
**Response**: None (MISO undefined)

Writes N bytes to the shared BRAM starting at word address `(addr_hi << 8) | addr_lo`. Bytes are packed into 32-bit words in little-endian order (byte 0 → bits 7:0, byte 1 → bits 15:8, etc.). The write address auto-increments every 4 bytes.

Transaction ends when CS_N goes high.

### 0x03 - READ_BRAM

**Request**: `[0x03] [addr_hi] [addr_lo] [len_hi] [len_lo] [dummy_0] ... [dummy_N-1]`
**Response**: `[---] [---] [---] [---] [---] [data_0] ... [data_N-1]`

Reads N bytes from the shared BRAM starting at word address `(addr_hi << 8) | addr_lo`, where N = `(len_hi << 8) | len_lo`. The FPGA begins responding on MISO after the 5th byte (first data byte aligned to byte 5). Master sends dummy bytes (0x00) to clock out the response.

Words are unpacked to bytes in little-endian order. Read address auto-increments every 4 bytes.

### 0x04 - STATUS

**Request**: `[0x04] [0x00] [0x00] [0x00] [0x00]`
**Response**: `[---] [status_0] [status_1] [status_2] [status_3]`

Returns a 4-byte status word:
- Byte 0: Boot state (0=waiting, 1=loading, 2=running, 0xFF=error)
- Byte 1: Flags (bit 0: READY pin state, bit 1: cmd_irq pending)
- Byte 2-3: Reserved

## Timing Constraints

- CS_N must be deasserted for at least 2 system clock cycles (80ns at 25MHz) between transactions.
- Maximum SPI clock: 12.5 MHz (system_clock / 2). Recommended: 10 MHz for margin.
- MISO output is valid on the falling edge of SPI_CLK.
