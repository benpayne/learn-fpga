# Quickstart: Pico W ROM Emulator + Virtual Disk

## Hardware Setup

### Wiring (Pico W → Colorlight i5 P3 Connector)

| Pico W Pin | Signal | FPGA P3 Pin |
|------------|--------|-------------|
| GP18 | SPI_CLK | D1 |
| GP19 | SPI_MOSI | C1 |
| GP16 | SPI_MISO | C2 |
| GP17 | SPI_CS_N | E3 |
| GP20 | READY | E2 |
| GP21 | RESET_N | D2 |
| GP22 | CMD_IRQ | B1 |
| GND | GND | GND |

Also connect Pico GP0 (UART RX) to FPGA J17 (TXD) via a 1K series resistor for serial snoop.

### Pico SD Card

Insert a FAT32-formatted microSD card into the Pico's SD card slot (SPI1: GP10-GP13). Create a `wifi.cfg` file:

```
ssid=YourNetwork
password=YourPassword
hostname=pico-rom
```

Copy your firmware to `/firmware/current.bin` on the SD card.

## Building

### FPGA Bitstream (one-time, includes SPI slave + boot stub)

```bash
cd FemtoRV
(cd FIRMWARE/spi_boot_stub && make clean spi_boot_stub.hex)
make colorlight_i5.synth
sudo openFPGALoader -c cmsisdap -v --file-type bin femtosoc.bit
```

### Pico W Firmware

```bash
cd pico_rom_emulator
mkdir build && cd build
cmake -DPICO_BOARD=pico_w ..
make -j4
# Hold BOOTSEL on Pico, plug USB, release
cp pico_rom_emulator.uf2 /media/$USER/RPI-RP2/
```

## Usage

### First Boot

1. Power on the Pico W (connected to FPGA via P4A PMOD)
2. Power on the FPGA
3. The Pico loads `/firmware/current.bin` into the FPGA's shared BRAM
4. Boot stub copies it to SDRAM and jumps — monitor/kernel is running

### Upload New Firmware (Web UI)

1. Open `http://pico-rom.local/` in a browser
2. Drag-and-drop a `.bin` file onto the upload area
3. Click "Reset" to reboot the FPGA with the new firmware

### Upload via Command Line

```bash
# Upload firmware (does NOT auto-reboot)
curl -X POST http://pico-rom.local/upload/fw -F "file=@monitor.bin"

# Upload a program file
curl -X POST http://pico-rom.local/upload/file -F "file=@hello.bin"

# Trigger FPGA reset + reload
curl -X POST http://pico-rom.local/reset -d '{"reload":true}'
```

### Makefile Integration

```makefile
PICO_HOST ?= pico-rom.local

deploy-fw: monitor.bin
	curl -s http://$(PICO_HOST)/upload/fw -F "file=@$<"
	curl -s http://$(PICO_HOST)/reset -d '{"reload":true}'

deploy: hello.bin
	curl -s http://$(PICO_HOST)/upload/file -F "file=@$<"
```

### Load Files from RetroKernel

```
> load /vdisk/bin/hello.bin
Loading from Pico virtual disk...
Loaded 8192 bytes to 0x810000
> go
```

### Fallback (No Pico)

If the Pico is not connected, the boot stub times out after 3 seconds and falls back to SD card boot (the FPGA's own SD card at `/sd/`).

## Verification Checklist

- [ ] Pico LED blinks on boot (WiFi connecting)
- [ ] `curl http://pico-rom.local/status` returns JSON
- [ ] FPGA boots to monitor prompt within 2 seconds
- [ ] Upload + reset cycle works from web UI
- [ ] `make deploy` uploads a file via curl
- [ ] `load /vdisk/bin/hello.bin` works from RetroKernel shell
- [ ] Disconnect Pico → FPGA falls back to SD boot within 3s
