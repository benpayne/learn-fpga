# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

This is **learn-fpga** by Bruno Levy - an educational repository for learning FPGA design, Yosys/nextpnr toolchain, and RISC-V processor design. The centerpiece is **FemtoRV**, a minimalistic RISC-V CPU designed for teaching and embedded applications.

**Your Custom Work (2024-2026):**
- Added PS2 keyboard controller with interrupt support and scan code decoder
- Created custom interrupt controller for FemtoRV (32 sources, edge-triggered)
- HDMI display GPU with per-character 16-color text mode + bitmap graphics + SDRAM framebuffer
- 4-voice 4-operator FM synthesizer with I2S output + sampled audio ring buffer
- SDRAM controller with burst reads, write-through cache, and video scanline fetch
- BIOS monitor with SD card boot and XMODEM upload
- RetroKernel: Unix-style shell with FAT32 filesystem, program loader
- Modified FemtoRV processors to integrate interrupts
- Target: Colorlight i5 board (ECP5 FPGA)
- **Use Case**: Retro computing co-processor - providing modern peripherals (PS2 keyboard, graphics, audio) to vintage CPUs (68k, 6502, 8086/286, Z80)

## Repository Structure

### Core Directories

- **FemtoRV/** - The main RISC-V CPU project
  - `RTL/PROCESSOR/` - CPU core variants (quark, electron, intermissum, gracilis, petitbateau)
  - `RTL/DEVICES/` - Peripheral devices (UART, LED, SPI, **YOUR PS2 controller**)
  - `RTL/femtosoc.v` - Complete SoC wrapper
  - `FIRMWARE/` - Example bare-metal programs, libraries
  - `TUTORIALS/` - Step-by-step CPU design tutorials
  - `BOARDS/` - Board-specific pin definitions
  - `TEST/` - Cocotb testbenches

- **Basic/** - Simple FPGA examples (blinker, UART, LED matrix, OLED)
- **LiteX/** - LiteX integration examples
- **Tools/** - Utility scripts
- **Notes/** - Development notes

### Your Custom Files

Located in `FemtoRV/RTL/DEVICES/`:
- `PS2Decoder.v` - PS2 keyboard controller (with interrupts)
- `InterruptController.v` - 32-source interrupt controller
- `Interrupt_bits.v` - Interrupt bit definitions
- `HardwareConfig_bits.v` - IO address bit assignments
- `cache.v` - 64-entry direct-mapped write-through SDRAM cache with RMW
- `synth/` - FM synthesizer (4-voice 4-op TDM, I2S, sine ROM, registers)
- `synth/audio_ringbuf.v` - 1024x16-bit sampled audio ring buffer (48kHz)

Located in `FemtoRV/RTL/SDRAM/`:
- `muchtoremember_burst.v` - Unified SDRAM controller (single-word + burst reads, row-crossing)
- `video_fetch_engine.v` - Scanline burst reader for framebuffer mode
- `video_line_buffer.v` - Ping-pong double line buffer (320 words × 2)

Located in `FemtoRV/lib/ps2-controller-lib/` (git submodule):
- PS2 decoder core, debounce, FIFO sub-modules

Located in `FemtoRV/lib/hdmi-display-lib/` (shared with retrocpu):
- `rtl/core/` - TMDS encoder, DVI transmitter, VGA timing generator
- `rtl/character/` - Character GPU: buffer, renderer, font ROM, registers
- `rtl/graphics/` - Graphics GPU: VRAM, palette, pixel renderer (1/2/4 BPP)
- `rtl/gpu_top.v` - Top-level GPU with char+graphics+framebuffer mux
- `wrappers/fpga/gpu_femtorv_wrapper.v` - FemtoRV 32-bit bus adapter
- `clock/gpu_pll.v` - ECP5 PLL for 25MHz pixel + 125MHz TMDS
- `data/font_data.hex` - 8x16 VGA font bitmap

Located in `FemtoRV/FIRMWARE/`:
- `monitor/` - BIOS monitor (SD boot, XMODEM upload, memory commands)
- `retrokernel/` - RetroKernel v0.1 (Unix shell, FAT32, program loader)
- `examples/` - User programs (bench, fbtest, showimg, play, sndtest, edit, etc.)
- `LIBFEMTORV32/ps2_keymap.h` - PS2 scan code to ASCII decoder with modifiers
- `gpu_text/` - HDMI text demo (16 colors, keyboard echo, scrolling)
- `blinky/` - Interrupt-driven PS2 keyboard + timer demo

Located in `FemtoRV/TOOLS/`:
- `xmodem_upload.py` - XMODEM binary uploader for BIOS monitor
- `kernel_upload.py` - File uploader for RetroKernel (load command)

Located in `FemtoRV/TEST/`:
- `ps2dec_tb.py` - Cocotb testbench for PS2 decoder
- `ic_tb.py` - Cocotb testbench for interrupt controller
- `timer_tb.py` - Cocotb testbench for timer
- `sdram_burst_tb.py` - Cocotb testbench for SDRAM controller (single, burst, row-crossing)
- `gpu_fb_tb.py` - Cocotb testbench for GPU framebuffer
- `line_buffer_tb.py` - Cocotb testbench for video line buffer
- `video_fetch_tb.py` - Cocotb testbench for video fetch engine

## FemtoRV CPU Variants

FemtoRV comes in multiple variants, each adding more features:

| Variant | ISA | Features | LUTs | Use Case |
|---------|-----|----------|------|----------|
| **quark** | RV32I | Base integer | ~1000 | Minimal, ASIC-friendly |
| **tachyon** | RV32I | Higher frequency | ~1000 | Speed-optimized |
| **electron** | RV32IM | + Multiply/Divide | ~1200 | Math operations |
| **intermissum** | RV32IM | + Interrupts + CSR | ~1300 | Event-driven systems |
| **gracilis** | RV32IMC | + Compressed | ~1500 | Code density |
| **petitbateau** | RV32IMFC | + Floating point | ~2000 | DSP, graphics |

**Your work:** Modified intermissum/gracilis/petitbateau variants to integrate custom interrupt controller.

## Retro Computing Co-Processor Architecture

### Vision
```
┌─────────────┐         ┌──────────────────────────┐
│  Retro CPU  │◄───────►│   FemtoRV Co-Processor   │
│ 68k/6502/   │  Bus    │                          │
│ 8086/Z80    │         │  ┌────────────────────┐  │
└─────────────┘         │  │  FemtoRV Core      │  │
                        │  │  (petitbateau)     │  │
                        │  └────────┬───────────┘  │
                        │           │              │
                        │  ┌────────┴───────────┐  │
                        │  │ Peripherals:       │  │
                        │  │ • PS2 Keyboard     │  │
                        │  │ • Interrupt Ctrl   │  │
                        │  │ • HDMI GPU (3mode) │  │
                        │  │ • FM Synth + PCM   │  │
                        │  │ • SD Card (FAT32)  │  │
                        │  │ • 8MB SDRAM        │  │
                        │  │ • SDRAM Cache      │  │
                        │  │ • Timer            │  │
                        │  └────────────────────┘  │
                        └──────────────────────────┘
```

### Benefits
- **Updatable firmware**: Add new features without hardware changes
- **Modern peripherals**: PS2/USB keyboards, VGA/HDMI, SD cards
- **Offload processing**: Graphics, audio synthesis, protocol handling
- **Small footprint**: <2000 LUTs, perfect for ASIC co-processor

## Development Status

### Upstream (Bruno Levy's learn-fpga)
- **Status**: Mature, stable, maintenance mode
- **Last core update**: May 2023 (Vivado compatibility fix)
- **Your version**: May 2024 (8 commits behind, but only documentation/board support)
- **Active development**: Moved to TordBoyau (pipelined core without MMU)

### Your Fork Status
- **Last build**: April 2026 (Colorlight i5)
- **Working features**:
  - FemtoRV petitbateau (RV32IMFC) at 25 MHz
  - 32KB BRAM (BIOS ROM) + 8MB SDRAM (main RAM, cached)
  - 64-entry direct-mapped write-through SDRAM cache with RMW
  - PS2 keyboard with interrupt-driven scan code decoder + keymap
  - HDMI GPU: 3 display modes (text, bitmap, SDRAM framebuffer)
  - FM synthesizer: 4-voice 4-op TDM, I2S + PWM output
  - Sampled audio: 1024-sample ring buffer at 48kHz, mixed with FM
  - SD card: SPI bit-bang, FAT32 read, BIOS auto-boot
  - BIOS monitor: memory commands, XMODEM upload, SD boot
  - RetroKernel v0.1: Unix shell, FAT32 dir/cat/cp/rm/mkdir, program loader
  - Edge-triggered interrupt controller (32 sources)
  - Timer with countdown and interrupt
  - UART (256-byte RX FIFO, TX holding register), LEDs, 7-segment
  - Cocotb testbenches for PS2, interrupt controller, timer, SDRAM, video
- **Performance**: 4.7 MIPS, 4.38 DMIPS (0.175 DMIPS/MHz), 952 KFLOPS, 3034 KB/sec memcpy
- **Resource usage**: LUTs 57% (13,937/24,288), Block RAM 71% (40/56), Multipliers 53% (15/28), PLLs 100% (2/2)
- **Timing margin**: Max 32.6 MHz (30% margin at 25 MHz target)
- **Remote**: https://github.com/benpayne/learn-fpga.git (branch: colorlight_i5_support)

### Upstream Changes Since Your Work
```bash
# You are 8 commits behind, changes are:
- Tang Nano 9K board support (Nov 2024)
- GOWIN FPGA examples
- Documentation updates on interrupts
- NO processor core changes
```

## Building and Testing

### Build for Colorlight i5 (Your Target Board)

```bash
cd FemtoRV

# Build firmware
(cd FIRMWARE && make libs)                             # rebuild libs if changed
(cd FIRMWARE/monitor && make clean monitor.hex)        # build BIOS monitor
(cd FIRMWARE/retrokernel && make retrokernel.bin)       # build kernel (uploaded to SD)
(cd FIRMWARE/examples && make clean all)               # build user programs

# Copy font data (required for GPU)
cp -f lib/hdmi-display-lib/data/font_data.hex font_data.hex

# Synthesize bitstream (includes BIOS in BRAM)
make colorlight_i5.synth                              # yosys + nextpnr + ecppack

# Program FPGA (volatile - lost on power cycle)
openFPGALoader -c cmsisdap -v --file-type bin femtosoc.bit

# Program FPGA (permanent - survives power cycle)
openFPGALoader -c cmsisdap -v -f --unprotect-flash --file-type bin femtosoc.bit

# Upload files to RetroKernel's SD card
python3 TOOLS/kernel_upload.py FIRMWARE/retrokernel/retrokernel.bin /dev/ttyACM0 /kernel.bin
python3 TOOLS/kernel_upload.py FIRMWARE/examples/bench.bin /dev/ttyACM0 /bench.bin
```

### Programming the FPGA

```bash
# Using openFPGALoader
openFPGALoader -b colorlight_i5 femtosoc.bit

# Or using your load script
make BOARD=colorlight_i5 load
```

### Running Tests

```bash
cd FemtoRV/TEST

# Run all testbenches
pytest ps2dec_tb.py          # PS2 decoder
pytest ic_tb.py              # Interrupt controller
pytest timer_tb.py           # Timer
pytest sdram_burst_tb.py     # SDRAM controller (single, burst, row-crossing)
pytest line_buffer_tb.py     # Video line buffer
pytest video_fetch_tb.py     # Video fetch engine

# View waveforms
gtkwave sim_build/ps2_decoder_device.fst
```

## Your Custom Hardware Architecture

### PS2 Controller (`PS2Decoder.v`)

**Interface:**
```verilog
module ps2_decoder_device (
    input  wire        reset,
    input  wire        clk,
    input  wire        rstrb,       // CPU read strobe
    output wire [31:0] rdata,       // Data to CPU
    input  wire        sel,         // Chip select
    output wire        interrupt,   // Pulse on key received
    output wire        data_ready,  // Data available flag
    input  wire        ps2_clk,     // PS2 clock input
    input  wire        ps2_data     // PS2 data input
);
```

**Features:**
- Dual-port FIFO for buffering keypresses
- Debouncing on PS2 clock line
- Edge detection for interrupt generation
- Status bits: key pressed, key released
- State machine: IDLE → DELAY → READ → DELAY2

**Memory Map:**
- Read returns: `{22'b0, status[1:0], scancode[7:0]}`
- Interrupt pulses for one clock when new key available

### Interrupt Controller (`InterruptController.v`)

**Interface:**
```verilog
module InterruptController(
    input wire         rst,
    input wire         clk,
    input wire         wstrb,             // Write strobe
    input wire         rstrb,             // Read strobe
    input wire         sel,               // Chip select
    input wire  [31:0] wdata,             // Data from CPU
    output wire [31:0] rdata,             // Data to CPU
    input wire  [31:0] interrupts,        // Device interrupt inputs
    output reg         interrupt_request  // To CPU
);
```

**Features:**
- 32 interrupt sources
- Edge-triggered interrupt detection
- Read: Returns current interrupt status register
- Write: Clear interrupts by writing 1s to corresponding bits
- Interrupt request asserts when any interrupt bit set

**Usage Pattern:**
1. Device raises interrupt line (pulse)
2. Controller latches it in status register
3. Raises `interrupt_request` to CPU
4. CPU reads status register (identifies source)
5. CPU services interrupt
6. CPU writes to status register to clear bits

## Pico W ROM Emulator + Virtual Disk (2026)

**Purpose**: Eliminate 3-5 minute FPGA re-synthesis cycle for firmware changes. The Pico W loads firmware over SPI into FPGA shared BRAM at boot, then serves files from its SD card as a virtual disk at runtime.

### Hardware Connections

Pin Assignment (P3 connector on Colorlight i5):
| Signal | FPGA Site | Pico GPIO | Direction |
|--------|-----------|-----------|-----------|
| SPI_CLK | D1 | GP18 | Pico → FPGA |
| SPI_MOSI | C1 | GP19 | Pico → FPGA |
| SPI_MISO | C2 | GP16 | FPGA → Pico |
| SPI_CS_N | E3 | GP17 | Pico → FPGA |
| READY | E2 | GP20 | FPGA → Pico |
| RESET_N | D2 | GP21 | Pico → FPGA (active low) |
| CMD_IRQ | B1 | GP22 | FPGA → Pico |

Pico W SD card on SPI1: GP10 (SCK), GP11 (MOSI), GP12 (MISO), GP13 (CS).
Serial snoop: Pico GP0 tapped to FPGA J17 (TXD) via 1K resistor.

### FPGA Side

- `FemtoRV/RTL/DEVICES/spi_slave_loader.v` - SPI slave peripheral (~250 LUTs, 0 extra BRAM)
- `FemtoRV/RTL/femtosoc.v` - 32KB dual-port shared BRAM at 0x100000, address decode, combined reset
- `FemtoRV/FIRMWARE/spi_boot_stub/` - 356-byte boot stub, lives in synthesis BRAM (4KB)
- `FemtoRV/FIRMWARE/LIBFEMTORV32/pico_disk.{h,c}` - CPU-side virtual disk API
- `FemtoRV/FIRMWARE/LIBFEMTORV32/mailbox_protocol.h` - Shared protocol header (used by both sides)
- `FemtoRV/TEST/spi_slave_tb.py` - Cocotb testbench

### Pico W Side

Located in `/pico_rom_emulator/` (Pico SDK CMake project):
- `src/main.c` - Dual-core entry (core0=WiFi+HTTP, core1=SPI+boot+files)
- `src/spi_loader.c` - Hardware SPI0 @ 10MHz, BRAM read/write to FPGA
- `src/sd_storage.c` - SPI1 FAT32 SD card (needs FatFs library integration)
- `src/boot_manager.c` - Boot sequence with A/B firmware rollback
- `src/file_server.c` - Mailbox command handler (CMD_OPEN/READ/DIR/etc.)
- `src/web_server.c` - lwIP HTTP server with REST API
- `src/serial_bridge.c` - Passive UART snoop, buffers output for web console
- `web/index.html` - Single-page web UI (status, upload, reset, serial, files, config)

### Protocols

- **SPI Protocol**: PING, WRITE_BRAM, READ_BRAM, STATUS - raw memory access
- **Mailbox Protocol**: CMD_OPEN, CMD_READ, CMD_WRITE, CMD_CLOSE, CMD_DIR, CMD_STAT, CMD_BOOT_LOAD - file operations in shared BRAM
- **Web API**: /status, /upload/fw, /upload/file, /files, /reset, /serial, /config

### File Path Routing

Unix-style mount points:
- `/sd/` → FPGA's local SD card (existing FAT32 driver)
- `/vdisk/` → Pico's virtual disk (mailbox protocol)

### Memory Map (Updated)

```
0x000000-0x000FFF   4KB BRAM (SPI boot stub - shrunk from 32KB)
0x100000-0x107FFF   32KB shared BRAM (dual-port, ROM emulator + mailbox)
0x400000+           IO devices (same, plus IO bit 9 = SPI loader)
0x800000-0xFFFFFF   8MB SDRAM (firmware loaded here at boot)
```

### Build / Deploy

```bash
# FPGA side
cd FemtoRV
(cd FIRMWARE/spi_boot_stub && make spi_boot_stub.hex)
make colorlight_i5.synth
openFPGALoader -c cmsisdap -v --file-type bin femtosoc.bit

# Pico W side (requires PICO_SDK_PATH set)
cd pico_rom_emulator
mkdir build && cd build
cmake -DPICO_BOARD=pico_w ..
make -j4
# Flash via USB (BOOTSEL mode)

# Push-to-deploy workflow
make -f FemtoRV/FIRMWARE/Makefile.deploy deploy-fw FILE=monitor.bin
make -f FemtoRV/FIRMWARE/Makefile.deploy deploy FILE=hello.bin
```

### Known Gaps

- SD storage driver is stubbed - needs FatFs library integration (carlk3/no-OS-FatFS-SD-SPI-RPi-Pico recommended)
- Serial TX to FPGA not wired (POST /serial is a no-op until SPI SERIAL_TX command added)
- T015 end-to-end boot test requires hardware verification

## Memory-Mapped I/O

FemtoRV uses memory-mapped I/O. Your Colorlight i5 memory map:

```
0x000000-0x007FFF   32KB BRAM (BIOS ROM with SD boot loader)
0x400000+           IO devices (one-hot addressing):
                      UART, LEDs, 7-seg, Timer, PS2 Keyboard,
                      GPU, FM Synth, SD Card, Interrupt Controller,
                      Hardware Config
0x800000-0x80FFFF   64KB kernel space (RetroKernel, loaded from SD)
0x810000-0x9FFFFF   ~2MB program space
0xA00000-0xA7CFFF   512KB framebuffer (640x400x16bpp, stride=2KB)
0xA7D000-0xEFFFFF   ~4.5MB free
0xF00000-0xFFFFF0   1MB stack (SDRAM, grows down)
```

SDRAM addresses (0x800000+) go through a 64-entry write-through cache.
Device addresses configured in `colorlight_i5_config.v` and `HardwareConfig_bits.v`

## Toolchain and Environment

### FPGA Synthesis Tools (Open Source)

```bash
# Yosys - Verilog synthesis
yosys --version

# nextpnr - Place and route
nextpnr-ecp5 --version  # For Colorlight i5

# OpenFPGALoader - Programming
openFPGALoader --version
```

### RISC-V Compiler

```bash
# Check installed toolchain
riscv32-unknown-elf-gcc --version
# OR
riscv64-unknown-elf-gcc --version

# For FemtoRV variants:
# - quark/tachyon: -march=rv32i -mabi=ilp32
# - electron/intermissum: -march=rv32im -mabi=ilp32
# - gracilis: -march=rv32imc -mabi=ilp32
# - petitbateau: -march=rv32imfc -mabi=ilp32f
```

### Simulation Tools

```bash
# Icarus Verilog - HDL simulator
iverilog --version

# Verilator - Fast simulator
verilator --version

# Cocotb - Python testbenches
pip3 show cocotb

# GTKWave - Waveform viewer
gtkwave --version
```

## Next Steps - Cleaning Up Your Fork

### 1. Commit Your Changes

```bash
cd ~/wip/learn-fpga

# Review your modifications
git status
git diff

# Create a feature branch
git checkout -b retro-coprocessor-2024

# Commit your PS2 controller
git add FemtoRV/RTL/DEVICES/PS2Decoder.v
git add FemtoRV/RTL/DEVICES/InterruptController.v
git add FemtoRV/RTL/DEVICES/Interrupt_bits.v
git add FemtoRV/RTL/DEVICES/ps2_controller/
git commit -m "Add PS2 keyboard controller with interrupt support

- PS2 decoder with dual-port FIFO buffering
- Edge-triggered interrupt controller (32 sources)
- Debouncing and state machine for PS2 protocol
- Cocotb testbench for verification
- Target: Retro computing co-processor applications"

# Commit processor modifications
git add FemtoRV/RTL/PROCESSOR/*.v
git commit -m "Integrate interrupt controller into FemtoRV variants"

# Commit tests
git add FemtoRV/TEST/ps2dec_tb.py
git commit -m "Add Cocotb testbench for PS2 decoder"
```

### 2. Create Your Fork on GitHub

```bash
# Fork BrunoLevy/learn-fpga on GitHub web interface
# Then update your remote:

git remote rename origin upstream
git remote add origin git@github.com:YOUR_USERNAME/learn-fpga.git
git push -u origin retro-coprocessor-2024
```

### 3. Merge Upstream Updates (Optional)

```bash
# Update from Bruno's repo
git fetch upstream
git merge upstream/master

# Resolve any conflicts (unlikely, as core hasn't changed)
```

## ASIC Flow for FemtoRV

FemtoRV is an excellent candidate for ASIC implementation via open-source tools.

### Why FemtoRV for ASIC?

- ✅ **Small**: <1000 LUTs for quark, <1500 for intermissum
- ✅ **Clean Verilog**: No FPGA-specific primitives
- ✅ **Synthesizable**: Designed for Yosys
- ✅ **Educational**: Easy to verify and understand
- ✅ **Proven**: Used in teaching, multiple implementations
- ✅ **Perfect for co-processor**: Small area, updatable firmware

### OpenLane/Sky130 Flow

```bash
# Install OpenLane (Docker recommended)
# See: https://openlane.readthedocs.io/

# Create OpenLane config for FemtoRV
mkdir -p openlane/femtorv_quark
cd openlane/femtorv_quark

# Create config.json for your design
# Start with minimal variant (quark) for first tapeout
```

**Estimated area on Sky130:**
- FemtoRV quark: ~0.01 mm²
- With PS2 + interrupts: ~0.015 mm²
- Plenty of room for audio/graphics peripherals

### ASIC Tapeout Options

1. **TinyTapeout** (Easiest)
   - Website: https://tinytapeout.com/
   - Submit window: Every ~6 months
   - Cost: ~$100-300
   - Size: 160x100 µm (tiny!)
   - Good for: Simple FemtoRV + 1-2 peripherals

2. **ChipIgnite / Efabless MPW** (Larger)
   - Website: https://efabless.com/chipignite
   - Size: Up to 10mm²
   - Good for: Full retro co-processor with multiple peripherals

3. **Zero to ASIC Course**
   - Website: https://zerotoasiccourse.com/
   - Includes TinyTapeout submission
   - Great for learning ASIC design

## Important Notes

### FemtoRV Limitations (By Design)

- ❌ **No MMU**: Cannot run Linux (only bare-metal/RTOS)
- ❌ **No Supervisor mode**: Machine mode only
- ❌ **No out-of-order**: Simple in-order pipeline
- ✅ **This is intentional**: Optimized for small size, educational clarity
- ℹ️ **Custom cache added**: 64-entry write-through cache for SDRAM (your addition, not upstream)

### For Linux, Consider:

- **kianRiscV**: RV32IMA with MMU, runs Linux, ~3000 LUTs
  - Already taped out on TinyTapeout TT06
  - GitHub: https://github.com/splinedrive/kianRiscV
- **VexRiscv**: Higher performance, used in LiteX
  - Larger, more complex, but very capable

### Your Retro Co-Processor Doesn't Need Linux!

For your use case (peripheral controller for retro computers):
- FemtoRV is perfect - small, simple, updatable firmware
- Bare-metal code or lightweight RTOS (FreeRTOS, Zephyr)
- Focus on peripheral drivers, not OS complexity

## Reference Documentation

### FemtoRV Tutorials

- **FROM_BLINKER_TO_RISCV**: Step-by-step CPU design (start here!)
  - Location: `FemtoRV/TUTORIALS/FROM_BLINKER_TO_RISCV/README.md`
  - Builds a RISC-V CPU from scratch in ~20 steps

- **DESIGN**: CPU architecture documentation
  - Location: `FemtoRV/TUTORIALS/DESIGN/`

- **Board tutorials**: IceStick, IceBreaker, ULX3S, ECP5, FOMU, Arty

### External Resources

- **Bruno Levy's page**: https://brunolevy.github.io/
- **RISC-V spec**: https://riscv.org/technical/specifications/
- **Yosys/nextpnr**: https://yosyshq.net/
- **Learn FPGA resources**: Listed in main README.md

## Common Development Commands

### Quick Build and Test

```bash
cd FemtoRV

# Full rebuild
(cd FIRMWARE && make libs)
(cd FIRMWARE/monitor && make clean monitor.hex)
cp -f lib/hdmi-display-lib/data/font_data.hex font_data.hex
make colorlight_i5.synth

# Program FPGA
openFPGALoader -c cmsisdap -v --file-type bin femtosoc.bit

# Upload files to SD card via RetroKernel
python3 TOOLS/kernel_upload.py FIRMWARE/examples/bench.bin /dev/ttyACM0 /bench.bin

# Connect serial terminal (115200 8N1, CMSIS-DAP USB)
screen /dev/ttyACM0 115200
# Or use: minicom -D /dev/ttyACM0 -b 115200
```

### Modifying Hardware

After changing Verilog files:
```bash
cd FemtoRV
make colorlight_i5.synth          # ~2-3 min (yosys + nextpnr + ecppack)
openFPGALoader -c cmsisdap -v --file-type bin femtosoc.bit
```

### Adding New Peripherals

1. Create device module in `RTL/DEVICES/your_device.v`
2. Add to `femtosoc.v` (instantiate and wire up)
3. Update `femtosoc_config.v` (add address mapping)
4. Write firmware driver in `FIRMWARE/`
5. Test and iterate

## Git Workflow Recommendations

### For Clean Development

```bash
# Create feature branches for each peripheral
git checkout -b feature/ps2-keyboard
git checkout -b feature/vga-controller
git checkout -b feature/audio-synth

# Keep main branch clean
git checkout main
git merge feature/ps2-keyboard

# Regularly sync with upstream (for updates)
git fetch upstream
git rebase upstream/master
```

### Before Committing

- Run synthesis to verify no errors
- Test on hardware if possible
- Update documentation
- Clean up generated files (don't commit .bit, .json)

## Project Vision: Retro Computing Co-Processor

Your goal is to create a modern peripheral controller for vintage computers using FemtoRV as the updatable firmware engine.

### Hardware Status

- ✅ **PS2 Keyboard** - Working (interrupt-driven, scan code decoder, modifier tracking)
- ✅ **Interrupt Controller** - Working (32 sources, edge-triggered, clear-by-writing-1s)
- ✅ **Timer** - Working (countdown with completion interrupt)
- ✅ **HDMI Character Display** - Working (40/80-col, per-char 16-color CGA palette)
- ✅ **HDMI Graphics Modes** - Working (1/2/4 BPP bitmap, 32KB VRAM, 16-entry RGB444 palette, VBlank sync)
- ✅ **HDMI Framebuffer** - Working (640x400 16bpp RGB565 from SDRAM, burst scanline fetch, ping-pong line buffer)
- ✅ **SD Card Interface** - Working (SPI bit-bang, FAT32, Digilent PMOD SD on P2: CS=P17, MOSI=R18, MISO=C18, SCK=U16)
- ✅ **SDRAM** - Working (EM638325 8MB, 32-bit, unified controller with burst + row-crossing)
- ✅ **SDRAM Cache** - Working (64-entry direct-mapped, write-through, RMW for byte/halfword stores)
- ✅ **FM Synthesizer** - Working (4-voice 4-op TDM, 8 presets, I2S + PWM, integrated into SoC)
- ✅ **Sampled Audio** - Working (1024x16-bit ring buffer at 48kHz, mixed with FM synth, play.c)
- ✅ **UART** - Working (115200 8N1, 256-byte RX FIFO, TX holding register)
- ✅ **BIOS Monitor** - Working (H/D/E/S/L/G/C/M, XMODEM upload, SD auto-boot, F5 40/80 toggle)
- ✅ **RetroKernel v0.1** - Working (Unix shell, FAT32 ls/cat/cp/rm/mkdir, program loader, SD boot)
- ✅ **Benchmarks** - 4.7 MIPS, 4.38 DMIPS (0.175 DMIPS/MHz), 952 KFLOPS, 3034 KB/sec memcpy
- 🔲 **USB Host** - Modern keyboards/mice
- 🔲 **Retro Bus Interface** - Connection to vintage CPUs

### Resource Usage
- LUTs: 57% (13,937/24,288)
- Block RAM: 71% (40/56 DP16KD)
- Multipliers: 53% (15/28)
- PLLs: 100% (2/2)
- Timing: Max 32.6 MHz (30% margin at 25 MHz)

### Memory Architecture
```
0x000000-0x007FFF   32KB BRAM (BIOS ROM with SD boot loader)
0x400000+           IO devices (GPU, Synth, UART, Timer, PS2, SD)
0x800000-0x80FFFF   64KB kernel space (RetroKernel)
0x810000-0x9FFFFF   ~2MB program space
0xA00000-0xA7CFFF   512KB framebuffer (640x400x16bpp, stride=2KB)
0xA7D000-0xEFFFFF   ~4.5MB free
0xF00000-0xFFFFF0   1MB stack (SDRAM, grows down)
```

### Development Roadmap

1. ~~**Monitor/Loader firmware**~~ ✅ Done
2. ~~**SD Card support**~~ ✅ Done (FAT32 read working)
3. ~~**SDRAM controller**~~ ✅ Done (8MB, cached, burst, row-crossing, code execution)
4. ~~**Audio synthesizer**~~ ✅ Done (4-voice FM + sampled PCM, I2S, integrated)
5. ~~**Sampled audio playback**~~ ✅ Done (ring buffer, 48kHz, play.c)
6. ~~**SDRAM framebuffer**~~ ✅ Done (640x400 16bpp, burst scanline fetch)
7. ~~**RetroKernel Phase 2**~~ ✅ Done (cat/cp/rm/mkdir, program loader)
8. ~~**RetroKernel Phase 3**~~ ✅ Done (SD boot, program execution from SD)
9. ~~**CPU benchmarks**~~ ✅ Done (Dhrystone 2.1, custom bench)
10. **Smart terminal mode** — VT100/ANSI escape code support in GPU
11. **FM synth improvements** — Operator feedback, LFO
12. **Cache upgrade** — 64 entries is limited; 256 entries exceeds timing margin at 25 MHz
13. **Retro bus interface** — Physical connection to vintage CPUs

### Use Cases

1. **Commodore 64** - Modern graphics, PS2 keyboard, SD storage
2. **Apple II** - VGA output, audio synthesis
3. **Z80 systems** - Fast math co-processor, modern I/O
4. **68k Macs** - Peripheral expansion

### GPU Architecture Notes

The HDMI display uses a tri-mode GPU (character + bitmap graphics + SDRAM framebuffer) with DVI/TMDS output:
- **Mode 0 (Text)**: 16-bit cells {bg[3:0], fg[3:0], char[7:0]}, 4-bit IRGB CGA palette, 40/80 column
- **Mode 1 (Bitmap)**: 1/2/4 BPP bitmap, 32KB VRAM in BRAM, 16-entry RGB444 CLUT, page flipping
- **Mode 2 (Framebuffer)**: 640x400 16bpp RGB565 from SDRAM, burst scanline fetch, ping-pong line buffer
- **GPU access**: Single 1-hot IO address, register index packed in wdata[12:8], value in wdata[7:0]
  - `GPU_WRITE(reg, val)` expands to `IO_OUT(IO_GPU, (reg << 8) | val)`
- **PLL**: gpu_pll.v generates 25MHz pixel + 125MHz TMDS from board clock (CLKFB_DIV=1, CLKOP_DIV=20)
- **DDR output**: ODDRX1F primitives in femtosoc.v for TMDS serialization
- **Framebuffer fetch**: video_fetch_engine.v issues 320-word bursts per scanline, row-crossing handled by SDRAM controller
- **Line buffer**: Ping-pong double buffer (2x320 words), hsync-driven swap, RGB565->RGB888 unpacking

### SDRAM Cache Architecture

- **64 entries x 1 word** (256 bytes), direct-mapped, register-based (combinatorial reads)
- **Write-through**: all writes go to SDRAM; cache updated simultaneously
- **Read-modify-write**: byte/halfword stores merge with cached data or fetch from SDRAM
- **Zero-stall read hits**: combinatorial data path, no added latency
- **Timing constraint**: 256 entries with distributed RAM (LUT-based) exceeds timing margin at 25 MHz (28.4 MHz vs 25 MHz); 64 entries gives 32.6 MHz (30% margin)
- **Cache upgrade findings**: ECP5 BRAM cannot provide zero-latency reads (always 1 clock cycle); distributed RAM works but 256:1 mux is too deep for 25 MHz

## Active Technologies

- Verilog (FPGA RTL) + Yosys/nextpnr-ecp5 (FPGA synthesis) + Cocotb (testbenches)
- C (RISC-V firmware, rv32imfc) + RISC-V GCC toolchain
- Python (upload tools, testbenches)
- Target: Colorlight i5 (ECP5 LFE5U-25F), 25 MHz

### Sub-project: 001-pico-rom-emulator
- C (Pico W, ARM Cortex-M0+) + Pico SDK 1.5+ (with CYW43 WiFi + lwIP)
- 32KB dual-port BRAM (FPGA shared memory), FAT32 microSD on Pico (SPI1)
