# Research: Pico W ROM Emulator + Virtual Disk

**Date**: 2026-04-18
**Feature**: 001-pico-rom-emulator

## R1: SPI Slave Clock Domain Crossing on ECP5

**Decision**: Oversampling approach -- synchronize SPI signals into the 25MHz system clock domain using 2-FF synchronizers, then edge-detect the synchronized SPI_CLK to sample MOSI.

**Rationale**: The system clock (25MHz) is 2.5x the SPI clock (10MHz), providing sufficient oversampling margin. This avoids needing a separate clock domain or FIFO, keeping the design simple. All state machine logic runs in the system clock domain.

**Alternatives considered**:
- Dual-clock FIFO: More robust at higher SPI speeds, but adds complexity and BRAM usage. Unnecessary at 10MHz.
- Direct SPI clock domain logic: Simpler but requires careful constraints for the SPI clock. Problematic because Pico SPI clock can glitch.

## R2: Dual-Port BRAM Inference on ECP5 (Yosys)

**Decision**: Use a single `reg` array with two `always @(posedge clk)` blocks (one per port). Yosys infers DP16KD primitives from this pattern. Add `(* no_rw_check *)` attribute to suppress read-during-write warnings.

**Rationale**: Yosys/nextpnr for ECP5 reliably infers true dual-port BRAM from this Verilog pattern. The existing FemtoRV codebase uses the same approach for single-port BRAM (femtosoc.v line 354). The ECP5 DP16KD primitive natively supports two independent read/write ports on the same clock.

**Alternatives considered**:
- Explicit DP16KD instantiation: Guarantees mapping but is vendor-specific and harder to simulate with Cocotb/Verilator.
- Separate single-port BRAMs with arbitration: Wastes BRAM and adds complexity.

## R3: Pico W SD Card on SPI1

**Decision**: Use Pico hardware SPI1 (GP10=SCK, GP11=MOSI, GP12=MISO, GP13=CS) for the Pico's own SD card, completely independent from SPI0 (GP16-GP19) used for the FPGA link.

**Rationale**: The RP2040 has two independent SPI peripherals. Using separate SPI buses means SD card access never blocks FPGA communication and vice versa. This is critical since core 1 handles both the FPGA SPI link and SD card file serving -- the two SPI peripherals operate independently at the hardware level.

**Alternatives considered**:
- Shared SPI bus with CS multiplexing: Would require careful arbitration and would block FPGA communication during SD access. Not viable for real-time file serving.
- PIO-based SD card: Possible on RP2040 but unnecessary when hardware SPI1 is available.

## R4: Pico W lwIP HTTP Server for Web UI

**Decision**: Use the Pico SDK's built-in CYW43 WiFi driver + lwIP TCP/IP stack with a custom HTTP server. Serve a single embedded HTML file with vanilla JS. REST API for uploads, status, reset, serial streaming.

**Rationale**: The Pico SDK includes CYW43 + lwIP as first-class supported components. A custom HTTP handler is simpler than integrating a full framework. The single-page HTML approach keeps flash usage minimal (<30KB gzipped). SSE (Server-Sent Events) provides real-time serial streaming without WebSocket complexity.

**Alternatives considered**:
- MicroPython with asyncio web server: Higher-level but much slower, larger flash footprint, and harder to integrate with the time-critical SPI/file serving on core 1.
- No web UI (CLI-only via serial): Faster to implement but loses the wireless convenience that makes this tool valuable.

## R5: Pico Dual-Core Task Split

**Decision**: Core 0 runs the WiFi stack (CYW43 + lwIP) + HTTP server + serial bridge. Core 1 runs the SPI master + boot sequencer + file server.

**Rationale**: The CYW43 WiFi driver on Pico W is cooperative and runs on core 0 by default. The SPI master and file server are time-sensitive (must respond to cmd_irq promptly) and benefit from running on a dedicated core without WiFi stack interference. The lwIP stack requires `cyw43_arch_poll()` calls which naturally fit in core 0's event loop.

**Alternatives considered**:
- Single-core with interrupts: Possible but WiFi stack latency spikes could delay file server response, violating the 500ms latency target.
- Core 0 for SPI, Core 1 for WiFi: Inverted from the SDK's default CYW43 architecture, would require non-standard initialization.

## R6: Mailbox Protocol Design

**Decision**: Fixed-layout shared memory mailbox with command/status registers and a 31KB data buffer. CPU writes commands + triggers cmd_irq pin. Pico reads commands via SPI, fulfills them, writes response/data back. CPU polls status register for completion.

**Rationale**: This is the classic disk controller pattern used in retro computing. It maps naturally to the dual-port BRAM architecture -- no complex protocol parsing in hardware, just raw memory read/write. The SPI protocol is a "dumb pipe" (WRITE_BRAM/READ_BRAM), and all file operation intelligence lives in software on both sides.

**Alternatives considered**:
- SPI command protocol with opcodes for each file operation: Would push protocol complexity into the FPGA hardware (larger state machine). The mailbox approach keeps the SPI slave simple (~250 LUTs).
- Interrupt-driven CPU-side (instead of polling): Could be added later, but polling is simpler for the boot stub and adequate for file access latency targets.

## R7: File Path Routing via Mount Points

**Decision**: Unix-style mount points in file paths: `/sd/` routes to the FPGA's local SD card (existing FAT32 driver), `/vdisk/` routes to the Pico virtual disk (mailbox protocol). No implicit search order.

**Rationale**: Explicit mount points eliminate ambiguity about which storage device serves a file. The CPU firmware library can dispatch based on the path prefix before touching any hardware. This is the most Unix-traditional approach and avoids surprising behavior when the same filename exists on both devices.

**Alternatives considered**:
- Search order (check Pico first, then FPGA SD): Implicit and potentially confusing. A stale file on one device could shadow a newer version on the other.
- Single device only (Pico replaces FPGA SD): Would break existing standalone operation when Pico is disconnected.

## R8: Available FPGA Pins for SPI + Control

**Decision**: Use 7 free pins on the P3 connector for the Pico SPI link. P3 has unused pins that don't conflict with any existing peripherals. No existing functions need to be disabled.

Pin assignments (P3 connector):
- SPI_CLK: D1
- SPI_MOSI: C1
- SPI_MISO: C2
- SPI_CS_N: E3
- READY: E2
- RESET_N: D2
- CMD_IRQ: B1

**Rationale**: The P3 connector has available pins that are not used by any existing peripheral (HDMI, SDRAM, SD card, PS2, audio, LEDs, 7-segment display all remain fully functional). This is the cleanest option -- no repurposing, no conflicts.

**Alternatives considered**:
- Repurpose 7-segment display (P4A): Would work but unnecessarily sacrifices an existing dev tool.
- Use commented-out button pins (K4, B2, E19): Only 3 pins available, insufficient for SPI (4) + control (3).

## R9: Boot BRAM Size Reduction

**Decision**: Shrink the synthesis-time boot BRAM from 32KB to 4KB. The boot stub code is ~1KB. The remaining 3KB provides margin for the fallback SD card boot path.

**Rationale**: The current 32KB BRAM holds the full monitor firmware. With the ROM emulator, the monitor becomes a payload loaded by the Pico into SDRAM -- it no longer needs to be in BRAM. The boot stub only needs to: initialize stack, set READY pin, poll mailbox, copy to SDRAM, jump. This frees 14 DP16KD blocks, of which 16 are used for the 32KB shared BRAM, netting +2 blocks total.

**Alternatives considered**:
- Keep 32KB boot BRAM and add shared BRAM on top: Would use 45/56 blocks (80%), too aggressive.
- Shrink to 2KB: Might be too tight for the fallback SD boot path which needs some FAT32 parsing code.
