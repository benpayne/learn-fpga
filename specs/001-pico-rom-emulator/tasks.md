# Tasks: Pico W ROM Emulator + Virtual Disk

**Input**: Design documents from `/specs/001-pico-rom-emulator/`
**Prerequisites**: plan.md, spec.md, research.md, data-model.md, contracts/

**Tests**: Cocotb testbench for SPI slave RTL (included as it's critical for hardware correctness). No unit tests for firmware unless requested.

**Organization**: Tasks are grouped by user story. FPGA RTL and boot stub are foundational (required by all stories). Pico firmware modules map to specific stories.

## Format: `[ID] [P?] [Story] Description`

- **[P]**: Can run in parallel (different files, no dependencies)
- **[Story]**: Which user story this task belongs to (e.g., US1, US2, US3)
- Include exact file paths in descriptions

---

## Phase 1: Setup

**Purpose**: Project initialization, pin assignments, config changes

- [x] T001 Add SPI loader pin definitions to FemtoRV/BOARDS/colorlight_i5.lpf (P3 connector: D1, C1, C2, E3, E2, D2, B1 as spi_slave_clk, spi_slave_mosi, spi_slave_miso, spi_slave_cs_n, pico_ready, fpga_reset_n, cmd_irq)
- [x] T002 [P] Add IO_SPI_LOADER_bit = 9 to FemtoRV/RTL/DEVICES/HardwareConfig_bits.v
- [x] T003 [P] Add NRV_IO_SPI_LOADER and NRV_SHARED_BRAM_SIZE defines to FemtoRV/RTL/CONFIGS/colorlight_i5_config.v (shrink NRV_RAM to 4096)
- [x] T004 [P] Create Pico W project scaffold: pico_rom_emulator/CMakeLists.txt with Pico SDK, CYW43, lwIP, FAT32 dependencies and pico_rom_emulator/src/main.c with empty core0/core1 entry points
- [x] T005 [P] Create shared mailbox protocol header with command opcodes, status values, error codes, and BRAM layout offsets — used by both FPGA firmware and Pico firmware. Place at FemtoRV/FIRMWARE/LIBFEMTORV32/mailbox_protocol.h and symlink/copy to pico_rom_emulator/src/mailbox_protocol.h

---

## Phase 2: Foundational (Blocking Prerequisites)

**Purpose**: FPGA hardware that ALL user stories depend on — SPI slave, shared BRAM, reset logic, boot stub

**CRITICAL**: No user story work can begin until this phase is complete

- [x] T006 Implement SPI slave module in FemtoRV/RTL/DEVICES/spi_slave_loader.v — 2-FF synchronizers for spi_clk/mosi/cs_n, edge detector, 8-bit shift register, command parser FSM (PING=0x01, WRITE_BRAM=0x02, READ_BRAM=0x03, STATUS=0x04), byte-to-word packer, word-to-byte unpacker for MISO, IO register for CPU side (ready_set, cmd_irq_trigger), per contracts/spi-protocol.md
- [x] T007 Write Cocotb testbench in FemtoRV/TEST/spi_slave_tb.py — test PING response (0xA5), WRITE_BRAM fills BRAM correctly, READ_BRAM returns written data, STATUS returns state word, cmd_irq pulse on IO write, CS_N deassert resets SPI state
- [x] T008 Integrate SPI slave and shared BRAM into FemtoRV/RTL/femtosoc.v — add dual-port 32KB shared_bram array with Port A on CPU bus (mem_address[20]==1 selects 0x100000-0x107FFF), Port B from SPI slave; add address decode (mem_address_is_shared vs mem_address_is_boot_ram); add memory bus mux for shared_rdata; instantiate spi_slave_loader with BRAM port and IO register wiring; add spi_loader_rdata to io_rdata OR chain; add combined reset logic (RESET & fpga_reset_n); add top-level ports for all 7 SPI/control pins
- [x] T009 Write boot stub firmware in FemtoRV/FIRMWARE/spi_boot_stub/spi_boot_stub.c with linker script spi_boot_stub.ld and Makefile — set READY pin, poll mailbox STATUS for DONE, copy data_buffer chunks from shared BRAM (0x100000+0x100) to SDRAM (0x800000), handle multi-chunk transfers, jump to SDRAM on completion, fall back to SD card boot (try_sd_boot) after 3-second timeout, per contracts/mailbox-protocol.md CMD_BOOT_LOAD flow
- [ ] T010 Synthesize bitstream with boot stub: verify spi_slave_loader + shared BRAM + boot stub compiles (cd FemtoRV && make colorlight_i5.synth), check LUT/BRAM usage stays within budget (~250 LUTs, 31/56 BRAM)

**Checkpoint**: FPGA hardware is ready. SPI slave accepts PING/WRITE/READ/STATUS. Boot stub polls mailbox. Cocotb tests pass. Synthesis succeeds.

---

## Phase 3: User Story 1 — Rapid Firmware Iteration (Priority: P1) MVP

**Goal**: Pico loads firmware into FPGA over SPI at boot. FPGA runs from SDRAM within 2 seconds.

**Independent Test**: Put a firmware .bin on the Pico's SD card as /firmware/current.bin. Power on FPGA. Verify it boots to the monitor prompt. Measure boot time < 2s. Disconnect Pico, verify SD card fallback within 3s.

### Implementation

- [x] T011 [US1] Implement SPI master driver in pico_rom_emulator/src/spi_loader.c and spi_loader.h — hardware SPI0 at 10MHz on GP16-GP19, functions: spi_init(), spi_ping() returning true if 0xA5 received, spi_write_bram(addr, data, len), spi_read_bram(addr, buf, len), spi_status(), per contracts/spi-protocol.md
- [x] T012 [US1] Implement SD card storage driver in pico_rom_emulator/src/sd_storage.c and sd_storage.h — hardware SPI1 on GP10-GP13, FAT32 via Pico SDK ff.h, functions: sd_init(), sd_read_file(path, buf, offset, len), sd_file_size(path), sd_read_wifi_config(ssid, password, hostname)
- [x] T013 [US1] Implement boot manager in pico_rom_emulator/src/boot_manager.c and boot_manager.h — boot_sequence(): assert fpga_reset_n LOW (GP21), wait 10ms, read /firmware/current.bin from SD, write to shared BRAM in 31KB chunks via spi_write_bram (set mailbox cmd_status=DONE after each chunk, wait for IDLE before next), release fpga_reset_n HIGH, wait for READY pin (GP20), handle CRC16 verification per FR-015
- [x] T014 [US1] Wire up main.c entry point in pico_rom_emulator/src/main.c — core1 entry calls sd_init(), spi_init(), boot_sequence(), then enters idle loop; core0 does nothing yet (placeholder for WiFi in US2); configure GP20 as input (READY), GP21 as output open-drain (RESET_N), GP22 as input (CMD_IRQ)
- [ ] T015 [US1] Build and test end-to-end boot: compile Pico firmware (cd pico_rom_emulator/build && cmake -DPICO_BOARD=pico_w .. && make), flash to Pico, place monitor.bin as /firmware/current.bin on SD card, power on FPGA, verify boot to monitor prompt within 2 seconds

**Checkpoint**: MVP complete. Pico loads firmware into FPGA at boot. Fallback to FPGA SD card works when Pico absent.

---

## Phase 4: User Story 2 — Wireless Firmware Upload (Priority: P2)

**Goal**: Web UI for uploading firmware, viewing status, triggering reset. Upload stores to SD card, does NOT auto-reboot.

**Independent Test**: Connect to http://pico-rom.local/, upload a .bin file, click reset, verify FPGA reboots with new firmware.

### Implementation

- [x] T016 [US2] Implement WiFi initialization and mDNS in pico_rom_emulator/src/web_server.c and web_server.h — read wifi.cfg from SD via sd_read_wifi_config(), connect CYW43 as station, register mDNS hostname, start lwIP httpd on port 80, run on core0
- [x] T017 [US2] Implement REST API handlers in pico_rom_emulator/src/web_server.c — GET /status (return JSON with state, fw_name, fw_size, uptime, wifi_rssi, sd_present, fpga_ready), POST /upload/fw (multipart parse, save to /firmware/current.bin on SD, move old to /firmware/backup.bin, return JSON with ok/size), POST /reset (call boot_sequence() on core1 via inter-core message, return JSON ok), per contracts/web-api.md
- [x] T018 [P] [US2] Create web UI HTML in pico_rom_emulator/web/index.html — single page with status panel (polls GET /status every 2s), firmware upload zone (drag-and-drop, file picker, progress bar, calls POST /upload/fw), reset button (calls POST /reset), combined "upload & reboot" convenience button; vanilla JS, <30KB pre-gzip
- [x] T019 [US2] Embed web UI into Pico firmware — add build step to gzip index.html and convert to C byte array in pico_rom_emulator/src/web_ui_data.h, serve from GET / handler with Content-Encoding: gzip
- [x] T020 [US2] Update core0 main loop in pico_rom_emulator/src/main.c — call web_server_init() after WiFi connects, run cyw43_arch_poll() in core0 loop; add inter-core FIFO message to trigger boot_sequence() on core1 when POST /reset received

**Checkpoint**: Web UI serves status, accepts firmware uploads to SD card, triggers reset+reload.

---

## Phase 5: User Story 3 — Virtual Disk File Access (Priority: P3)

**Goal**: CPU can open/read/close files and list directories on the Pico's SD card via the mailbox protocol at runtime.

**Independent Test**: Boot to RetroKernel, run `load /vdisk/bin/hello.bin`, verify program loads and executes.

### Implementation

- [x] T021 [US3] Implement file server on Pico in pico_rom_emulator/src/file_server.c and file_server.h — file_server_loop(): poll CMD_IRQ pin (GP22), on rising edge read mailbox via spi_read_bram(0x000, 128), dispatch on cmd_opcode: CMD_OPEN opens file from SD (strip /vdisk/ prefix), CMD_READ reads chunk into data_buffer via spi_write_bram, CMD_DIR lists directory entries, CMD_CLOSE closes file, CMD_STAT returns size; write status/results back to mailbox; per contracts/mailbox-protocol.md
- [x] T022 [US3] Integrate file server into core1 loop in pico_rom_emulator/src/main.c — after boot_sequence() completes, enter file_server_loop() which runs indefinitely polling CMD_IRQ
- [x] T023 [P] [US3] Implement CPU-side virtual disk library in FemtoRV/FIRMWARE/LIBFEMTORV32/pico_disk.c and pico_disk.h — functions: pico_open(path) writes filename+CMD_OPEN to shared BRAM mailbox at 0x100000, pulses cmd_irq via IO_OUT, polls cmd_status for DONE/ERROR, returns file_size; pico_read(dest, offset, len) writes CMD_READ+offset+length, polls, copies data_buffer to dest; pico_close() writes CMD_CLOSE; pico_readdir(path, entries, max) writes CMD_DIR, parses dir_entry_buf; per contracts/mailbox-protocol.md
- [ ] T024 [US3] Integrate /vdisk/ path routing into RetroKernel file access — modify FemtoRV/FIRMWARE/retrokernel/os_file.c to check path prefix: /vdisk/ dispatches to pico_open/pico_read/pico_close, /sd/ dispatches to existing FAT32 sd_* functions; update os_loader.c to support /vdisk/ paths in load command
- [ ] T025 [US3] Rebuild firmware libs and test: (cd FemtoRV/FIRMWARE && make libs), build a test program as /vdisk/bin/hello.bin on Pico SD, boot FPGA, run `load /vdisk/bin/hello.bin` from RetroKernel shell, verify execution

**Checkpoint**: CPU can open, read, and list files from the Pico's SD card via mailbox protocol. Both /sd/ and /vdisk/ paths work.

---

## Phase 6: User Story 4 — Remote Serial Monitoring (Priority: P4)

**Goal**: FPGA serial output visible in web browser console in real-time.

**Independent Test**: Run printf firmware on FPGA, open web UI serial console, verify output appears with <500ms latency.

### Implementation

- [x] T026 [US4] Implement serial bridge in pico_rom_emulator/src/serial_bridge.c and serial_bridge.h — configure Pico UART0 RX on GP0 at 115200 baud (tapped to FPGA TXD J17 via 1K resistor), circular buffer (4KB) for received data, serial_bridge_init(), serial_bridge_poll() reads available UART bytes into buffer, serial_bridge_read(buf, max_len) returns buffered data
- [x] T027 [US4] Add SSE serial streaming endpoint to pico_rom_emulator/src/web_server.c — GET /serial returns Content-Type: text/event-stream, polls serial_bridge_read() and sends data events as base64 JSON; POST /serial accepts {text} and delivers bytes to FPGA via SPI mailbox SERIAL_TX (or via dedicated IO register write); per contracts/web-api.md
- [x] T028 [US4] Add serial console widget to pico_rom_emulator/web/index.html — terminal-style div with auto-scroll, connects to GET /serial via EventSource, decodes base64 data, appends to terminal; text input field + send button calls POST /serial
- [x] T029 [US4] Initialize serial bridge in pico_rom_emulator/src/main.c — call serial_bridge_init() on core0 after WiFi init, call serial_bridge_poll() in core0 main loop alongside cyw43_arch_poll()

**Checkpoint**: Serial output from FPGA appears in web browser. Bidirectional text exchange works.

---

## Phase 7: User Story 5 — Push-to-Deploy Workflow (Priority: P5)

**Goal**: `curl` or web UI can upload arbitrary files to Pico SD card, immediately available to FPGA via /vdisk/.

**Independent Test**: `curl -X POST http://pico-rom.local/upload/file -F "file=@hello.bin"`, then `load /vdisk/bin/hello.bin` from RetroKernel.

### Implementation

- [x] T030 [US5] Add file management endpoints to pico_rom_emulator/src/web_server.c — POST /upload/file (multipart parse, save to /bin/ on SD by default, optional path query param, replace existing), GET /files (list files in /bin/ on SD as JSON array), DELETE /files/:name (remove file from SD); per contracts/web-api.md
- [x] T031 [US5] Add file manager panel to pico_rom_emulator/web/index.html — list uploaded files (polls GET /files), delete button per file, file upload area for general files (separate from firmware upload), show file sizes
- [x] T032 [US5] Add example Makefile targets to FemtoRV/FIRMWARE/Makefile.deploy — deploy-fw target (curl upload firmware + reset), deploy target (curl upload file to /bin/), PICO_HOST variable defaulting to pico-rom.local
- [ ] T033 [US5] End-to-end test: build hello.bin, run `make deploy`, verify file appears in GET /files, load from RetroKernel via `load /vdisk/bin/hello.bin`, verify execution

**Checkpoint**: Full push-to-deploy workflow operational. Edit→compile→`make deploy`→load from shell.

---

## Phase 8: Polish & Cross-Cutting Concerns

**Purpose**: Reliability, A/B firmware, configuration

- [x] T034 [P] Add GET /config and POST /config endpoints to pico_rom_emulator/src/web_server.c — read/write wifi.cfg on SD card, return reboot_required flag; per contracts/web-api.md
- [x] T035 [P] Add config panel to pico_rom_emulator/web/index.html — show current hostname/SSID, allow editing, save button
- [x] T036 Implement A/B firmware rollback in pico_rom_emulator/src/boot_manager.c — on boot, if /firmware/current.bin fails CRC or is missing, try /firmware/backup.bin; add boot_count tracking to detect crash loops
- [ ] T037 Run quickstart.md validation — follow all steps in specs/001-pico-rom-emulator/quickstart.md end-to-end, verify each checkbox passes
- [x] T038 Update FemtoRV/CLAUDE.md with ROM emulator documentation — add Pico ROM emulator section with pin assignments, build commands, usage instructions

---

## Dependencies & Execution Order

### Phase Dependencies

- **Phase 1 (Setup)**: No dependencies — start immediately
- **Phase 2 (Foundational)**: Depends on Phase 1 — BLOCKS all user stories
- **Phase 3 (US1)**: Depends on Phase 2 — MVP, must complete first
- **Phase 4 (US2)**: Depends on Phase 3 (needs boot_manager for reset/reload)
- **Phase 5 (US3)**: Depends on Phase 2 only (file server is independent of WiFi)
- **Phase 6 (US4)**: Depends on Phase 4 (needs web server infrastructure)
- **Phase 7 (US5)**: Depends on Phase 4 + Phase 5 (needs web upload + virtual disk)
- **Phase 8 (Polish)**: Depends on all desired user stories being complete

### User Story Dependencies

```
Phase 2 (Foundational)
    ├──► US1 (P1: Boot from Pico) ──► US2 (P2: WiFi Upload) ──► US4 (P4: Serial Monitor)
    │                                       │
    └──► US3 (P3: Virtual Disk) ────────────┴──► US5 (P5: Push-to-Deploy)
```

### Parallel Opportunities

- **Phase 1**: T001-T005 all run in parallel (different files)
- **Phase 2**: T006 and T007 can overlap (test before module complete for TDD). T008 depends on T006. T009 depends on T008.
- **Phase 3**: T011 and T012 can run in parallel (SPI master and SD driver are independent files)
- **Phase 5**: T023 (CPU-side pico_disk.c) can run in parallel with T021 (Pico-side file_server.c)
- **US3 and US2**: Can be developed in parallel after US1 is complete (US3 only needs Phase 2, US2 needs US1)

---

## Parallel Example: Phase 1 Setup

```
All setup tasks in parallel (different files):
  T001: Pin definitions in colorlight_i5.lpf
  T002: IO bit in HardwareConfig_bits.v
  T003: Config defines in colorlight_i5_config.v
  T004: Pico project scaffold
  T005: Shared mailbox protocol header
```

## Parallel Example: User Story 1

```
After Phase 2 completes, these two are independent:
  T011: SPI master driver (spi_loader.c)
  T012: SD card driver (sd_storage.c)

Then sequential:
  T013: Boot manager (depends on T011 + T012)
  T014: Main entry point (depends on T013)
  T015: End-to-end test (depends on T014)
```

---

## Implementation Strategy

### MVP First (User Story 1 Only)

1. Complete Phase 1: Setup (all parallel)
2. Complete Phase 2: Foundational (SPI slave + shared BRAM + boot stub)
3. Complete Phase 3: User Story 1 (Pico loads firmware → FPGA boots)
4. **STOP and VALIDATE**: Power on, verify boot < 2s, verify SD fallback
5. This alone eliminates the 3-5 minute re-synthesis cycle

### Incremental Delivery

1. Setup + Foundational → FPGA hardware ready
2. US1 → Firmware loads from Pico at boot (MVP!)
3. US2 → WiFi upload via web browser
4. US3 → Virtual disk file access from RetroKernel
5. US4 → Serial monitoring in browser
6. US5 → Push-to-deploy with `make deploy`
7. Each story adds value without breaking previous stories

---

## Notes

- [P] tasks = different files, no dependencies
- [Story] label maps task to specific user story for traceability
- FPGA synthesis (T010) is the integration gate — if it fails, debug before proceeding
- Cocotb test (T007) should be run after T006 and before T008 to catch SPI slave bugs early
- The Pico firmware is a separate build from the FPGA bitstream — changes to Pico code don't require re-synthesis
- Serial snoop (US4) requires a 1K resistor between Pico GP0 and FPGA J17 (TXD) — this is a hardware wiring step, not a software task
