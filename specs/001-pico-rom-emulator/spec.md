# Feature Specification: Pico W ROM Emulator + Virtual Disk

**Feature Branch**: `001-pico-rom-emulator`
**Created**: 2026-04-18
**Status**: Draft
**Input**: User description: "Pico W ROM Emulator + Virtual Disk system for FemtoRV FPGA. Raspberry Pi Pico W connected via SPI to Colorlight i5 ECP5 FPGA. 32KB dual-port shared BRAM serves as ROM emulator at boot and virtual disk controller at runtime via mailbox protocol. Pico W provides WiFi web UI for firmware upload, serial monitoring, reset control, and network file fetching from dev machine."

## User Scenarios & Testing *(mandatory)*

### User Story 1 - Rapid Firmware Iteration (Priority: P1)

As an FPGA developer, I want to update my firmware on the running system in seconds rather than waiting minutes for full FPGA re-synthesis, so I can iterate quickly during software development.

**Why this priority**: This is the core value proposition. Without fast firmware loading, the entire system has no purpose. Currently every firmware change requires a ~3-5 minute synthesis + reprogram cycle.

**Independent Test**: Store a firmware binary on the Pico, power on the FPGA, and verify the firmware boots and runs correctly. Measure total time from power-on to running code.

**Acceptance Scenarios**:

1. **Given** a compiled firmware binary stored on the Pico, **When** the FPGA is powered on or reset, **Then** the Pico loads the firmware into the FPGA and the system boots to a functional state within 2 seconds.
2. **Given** a running FPGA system, **When** the developer triggers a reset-and-reload, **Then** the system reboots with the currently stored firmware without manual intervention.
3. **Given** no Pico is connected, **When** the FPGA powers on, **Then** the system falls back to SD card boot within 3 seconds, preserving standalone operation.

---

### User Story 2 - Wireless Firmware Upload (Priority: P2)

As an FPGA developer, I want to upload new firmware binaries over WiFi from my web browser, so I can update firmware without physically touching the hardware or swapping cables.

**Why this priority**: WiFi upload eliminates the physical workflow friction. Without it, the developer still needs a direct connection to the Pico to update firmware, which reduces but does not eliminate the development pain.

**Independent Test**: Open the web UI in a browser, upload a .bin file, and verify the FPGA reboots with the new firmware.

**Acceptance Scenarios**:

1. **Given** the Pico W is connected to the local WiFi network, **When** the developer navigates to the Pico's web interface, **Then** a dashboard is displayed showing system status (FPGA state, firmware name, firmware size).
2. **Given** the web UI is open, **When** the developer uploads a .bin firmware file, **Then** the file is stored on the Pico's SD card. The FPGA is NOT automatically rebooted; the developer triggers reboot separately via the reset control. The web UI may offer a combined "upload and reboot" convenience action.
3. **Given** the web UI is open, **When** the developer clicks a reset control, **Then** the FPGA resets and reloads the current firmware.

---

### User Story 3 - Virtual Disk File Access (Priority: P3)

As a developer of the RetroKernel, I want the CPU to be able to request and load files by name from the Pico at runtime, so programs and data can be served to the FPGA system without an SD card.

**Why this priority**: The virtual disk transforms the Pico from a one-shot boot loader into a persistent development companion. It enables file loading, program execution, and data access during runtime -- but the system is fully useful without it (SD card still works for runtime file access).

**Independent Test**: From the RetroKernel shell, run a load command that fetches a program from the Pico and executes it.

**Acceptance Scenarios**:

1. **Given** the system is booted and the Pico is connected, **When** the CPU firmware opens a file by name, **Then** the Pico locates the file and makes its contents available for the CPU to read in chunks.
2. **Given** a file larger than the shared buffer, **When** the CPU requests sequential chunks, **Then** all chunks are delivered correctly and the complete file is assembled in working memory.
3. **Given** the CPU requests a file that does not exist, **Then** an error status is returned and the system remains stable.
4. **Given** the CPU requests a directory listing, **When** the Pico processes the request, **Then** a list of available files is returned to the CPU.

---

### User Story 4 - Remote Serial Monitoring (Priority: P4)

As a developer debugging firmware, I want to view the FPGA's serial output in my web browser, so I can monitor program output wirelessly without a separate terminal window and USB serial cable.

**Why this priority**: Serial monitoring is a convenience feature. The existing USB-serial connection continues to work independently, so this adds wireless convenience but is not essential.

**Independent Test**: Run firmware that prints to the serial port, open the web UI serial console, and verify output appears in real-time.

**Acceptance Scenarios**:

1. **Given** the FPGA is running firmware that outputs to the serial port, **When** the developer opens the serial console in the web UI, **Then** serial output appears in real-time.
2. **Given** the serial console is open, **When** the developer types text into the input field and sends it, **Then** the text is delivered to the FPGA firmware.

---

### User Story 5 - Push-to-Deploy Workflow (Priority: P5)

As a developer with a build system on my workstation, I want a simple build step (e.g., `make deploy`) that pushes compiled binaries to the Pico's storage over WiFi, so I can compile on my PC and have files immediately available to the FPGA without any custom tools -- just a standard HTTP upload via `curl` or the web UI.

**Why this priority**: This is the polished development workflow. It builds on the web UI (P2) file upload capability and the virtual disk (P3). No special software is required on the dev machine -- just `curl` or a browser.

**Independent Test**: Add a Makefile target that uploads a .bin file via `curl`, then load it from the RetroKernel shell and verify it runs.

**Acceptance Scenarios**:

1. **Given** the Pico is on the local network, **When** the developer runs a build command that uploads a file via the web API, **Then** the file is stored on the Pico's local storage and is immediately available to the FPGA via the virtual disk.
2. **Given** multiple files have been uploaded, **When** the CPU requests a directory listing, **Then** all uploaded files appear in the listing.
3. **Given** a file with the same name already exists, **When** a new version is uploaded, **Then** the old version is replaced.

---

### Edge Cases

- What happens when the Pico loses WiFi mid-upload? The upload fails and returns an error to the client. Files already stored on the SD card are unaffected. The CPU-side virtual disk operates entirely over the local SPI link and is not affected by WiFi state.
- What happens if the developer uploads a corrupt or incompatible firmware binary? The FPGA boots but the firmware crashes. The developer can use the web UI to reset and upload a corrected binary. The boot stub itself is immutable and always recoverable.
- What happens if the FPGA resets while the Pico is mid-file-serving? The shared memory contents are undefined after reset. The Pico detects the reset via the status pin, re-enters the boot sequence, and reloads firmware.
- What happens when the firmware is larger than the shared buffer? The boot stub and Pico coordinate chunked transfers, copying each buffer-full to working memory before loading the next chunk.
- What happens if both the Pico and SD card are absent? The boot stub times out (3 seconds) and halts. The system is non-functional but does not crash or corrupt state.
- What happens if the physical connection between Pico and FPGA is interrupted? The boot stub times out waiting for completion status and falls back to SD card boot if available.

## Requirements *(mandatory)*

### Functional Requirements

- **FR-001**: System MUST provide a shared memory buffer visible to both the FPGA CPU and the external companion device, enabling data exchange through a standard memory-mapped interface.
- **FR-002**: System MUST load firmware from the companion device into FPGA working memory and begin execution within 2 seconds of power-on or reset.
- **FR-003**: System MUST include an immutable boot stub in the FPGA that orchestrates firmware loading and cannot be overwritten by the companion device.
- **FR-004**: System MUST fall back to SD card boot if the companion device is not detected within 3 seconds, preserving standalone FPGA operation.
- **FR-005**: System MUST allow the companion device to remotely reset the FPGA via a dedicated control signal.
- **FR-006**: System MUST support a command-based protocol in shared memory, allowing the CPU to request file operations (open, read, close, directory listing) from the companion device at runtime. File paths use Unix-style mount points (`/sd/` for FPGA SD card, `/vdisk/` for companion virtual disk) to explicitly select the storage device.
- **FR-007**: System MUST support chunked file transfers for files larger than the shared data buffer, with the CPU and companion device coordinating handoff of each chunk.
- **FR-008**: System MUST provide a WiFi-accessible web interface for uploading firmware, viewing system status, triggering resets, and managing stored files.
- **FR-009**: System MUST allow the companion device to passively monitor the FPGA's serial output and stream it to the web interface in real-time.
- **FR-010**: System MUST support file uploads to the companion device's local storage via the web API, enabling a push-to-deploy workflow using standard tools (e.g., `curl`, browser upload).
- **FR-011**: System MUST provide a CPU-side firmware library with clean file access functions (open, read, close, directory listing) that abstract the underlying communication protocol.
- **FR-012**: System MUST store at least two firmware image slots, enabling rollback to a previous working firmware if a new upload fails to boot.
- **FR-013**: System MUST signal command readiness from the CPU to the companion device via a dedicated signal, avoiding the need for continuous polling.
- **FR-014**: System MUST NOT clear the shared memory buffer contents during FPGA reset, since the companion device fills it before releasing the CPU from reset.
- **FR-015**: System MUST verify firmware integrity during transfer using a checksum mechanism.

### Key Entities

- **Shared Memory Buffer**: A dual-port memory block within the FPGA. One port is accessible by the CPU via the standard memory bus; the other port is accessible by the companion device interface. Contains a mailbox region (command/status registers) and a data buffer region.
- **Mailbox**: A fixed-layout structure at the beginning of the shared memory buffer. Contains command opcode, status, filename, file offset, transfer length, file size, error code, and flags. Provides the CPU-to-companion communication channel.
- **Boot Stub**: A small, immutable program stored in the FPGA bitstream. Its sole purpose is to wait for the companion device to load firmware, copy it to working memory, and jump to it. Falls back to SD card boot on timeout.
- **Companion Interface**: An FPGA peripheral that handles communication with the external companion device and reads/writes the shared memory buffer. Also provides a CPU-accessible register for status and command signaling.
- **File Server**: The companion-device-side service that monitors the mailbox for CPU commands and fulfills file requests from local storage (SD card or onboard flash).
- **Firmware Image Slot**: A designated location on the companion device's storage that holds a complete FPGA firmware binary. Two slots enable A/B firmware management.
- **Companion SD Card**: Removable storage on the companion device. Holds firmware images, user-uploaded files, and data files. Provides ample storage without consuming onboard flash.

## Success Criteria *(mandatory)*

### Measurable Outcomes

- **SC-001**: Developer can go from a compiled firmware binary to running code on the FPGA in under 2 seconds (compared to the current ~3-5 minute synthesis cycle).
- **SC-002**: Firmware upload via the WiFi web interface completes successfully with verified integrity for binaries up to 512KB.
- **SC-003**: The FPGA boots from SD card within 5 seconds when the companion device is not connected, maintaining full standalone operation.
- **SC-004**: File requests from the CPU (open + read of a 64KB file) complete within 500 milliseconds.
- **SC-005**: The web interface loads and displays system status within 3 seconds on a standard WiFi connection.
- **SC-006**: Serial output from the FPGA appears in the web console with less than 500ms latency.
- **SC-007**: The system handles at least 100 consecutive firmware upload-reset-boot cycles without failure.
- **SC-008**: File upload from a dev machine to the companion device completes for a 64KB file within 2 seconds via WiFi.
- **SC-009**: FPGA resource overhead for the ROM emulator hardware does not exceed 3% of total available logic resources and no more than 5 additional memory blocks.

## Assumptions

- The companion device has local removable storage (SD card) for firmware images and user files, plus onboard flash for its own firmware and web UI assets.
- Free pins on the FPGA's P3 connector are used for the companion device signals. No existing peripherals are displaced.
- The FPGA system clock is at least twice the communication bus speed, enabling reliable data capture.
- WiFi credentials are stored in a plain-text config file on the companion device's SD card (e.g., `wifi.cfg`). The developer edits this file before first use. The device operates as a station on an existing network.
- The existing USB-serial connection between the FPGA and host computer continues to function independently of the companion device serial bridge.
- File paths use Unix-style mount points to select the storage device: `/sd/` for the FPGA's local SD card, `/vdisk/` for the Pico virtual disk. For example, `/vdisk/bin/hello.bin` or `/sd/kernel.bin`. Paths are forward-slash delimited, null-terminated, maximum 63 characters.
- Only one file can be open at a time through the virtual disk interface (single-threaded file access model).

## Clarifications

### Session 2026-04-18

- Q: How are WiFi credentials configured for first-time setup? → A: Config file on SD card (e.g., `wifi.cfg` with SSID and password in plain text).
- Q: Should firmware upload auto-trigger FPGA reboot? → A: No. Upload stores only; reboot is a separate developer action. Web UI may offer a combined convenience button.
- Q: How does the CPU select between FPGA SD card and Pico virtual disk at runtime? → A: Unix-style mount-point paths. `/sd/` routes to FPGA SD card, `/vdisk/` routes to Pico virtual disk. No implicit search order.

## Scope Boundaries

### In Scope

- Communication interface peripheral for the FPGA
- Dual-port shared memory with mailbox protocol
- Boot stub firmware for FPGA
- Companion device firmware (communication master, file server, boot manager)
- WiFi web interface (upload, status, reset, serial, file management)
- CPU-side firmware library for virtual disk access
- Push-to-deploy file upload via web API (standard `curl` or browser)
- Local SD card storage on companion device for files and firmware
- Passive serial monitoring (snoop mode)
- Remote FPGA reset from companion device

### Out of Scope

- Full bidirectional serial relay (intercepting existing serial connection) -- deferred to future work
- Companion device over-the-air self-update -- deferred to polish phase
- Access point mode for WiFi (only station mode supported initially)
- On-demand network fetch from dev machine (Pico pulling files over WiFi) -- push model used instead
- File write-back from CPU to companion device storage (read-only virtual disk initially, write support in later phases)
- Custom software or daemons required on the developer's PC (only standard tools like `curl` or a browser are needed)
- Integration with the retro bus interface (vintage CPU connection)
- Changes to the FPGA synthesis flow or bitstream format
