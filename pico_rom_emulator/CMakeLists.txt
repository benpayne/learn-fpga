cmake_minimum_required(VERSION 3.13)

# Pull in Pico SDK (must set PICO_SDK_PATH env var)
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(pico_rom_emulator C CXX ASM)
set(CMAKE_C_STANDARD 11)

pico_sdk_init()

# Enable FatFs SD driver debug output (DBG_PRINTF -> my_printf -> printf)
# Remove NDEBUG so TRACE_PRINTF/DBG_PRINTF are emitted.
add_compile_options(-UNDEBUG)

# no-OS-FatFS-SD-SPI-RPi-Pico library (Carl Kugler)
# Provides FAT32 + SD card (SPI) via the FatFs_SPI INTERFACE target.
add_subdirectory(lib/no-OS-FatFS/FatFs_SPI build_fatfs)

# glue.c routes FatFs drive 1 to the disk image (see src/img_disk.h), so the
# vendored library needs our headers on its include path.
target_include_directories(FatFs_SPI INTERFACE ${CMAKE_CURRENT_LIST_DIR}/src)

add_executable(pico_rom_emulator
    src/main.c
    src/sd_storage.c
    src/hw_config.c
    src/web_server.c
    src/serial_bridge.c
    # 006: rosco_m68k SD card emulator.
    # spi_loader.c / boot_manager.c / file_server.c are deliberately absent:
    # they drove the FPGA mailbox link from 001 and have no counterpart here.
    src/sd_emu.c
    src/sd_slave.c
    src/sd_image.c
    src/fatdir.c
    src/img_disk.c
    src/snapshot.c
    src/rosco_reset.c
)

# 006: PIO SPI-slave program for the rosco SD card emulator.
pico_generate_pio_header(pico_rom_emulator ${CMAKE_CURRENT_LIST_DIR}/src/sd_slave.pio)

# Enable USB serial for debug output
pico_enable_stdio_usb(pico_rom_emulator 1)
pico_enable_stdio_uart(pico_rom_emulator 0)

target_include_directories(pico_rom_emulator PRIVATE
    src
    lib/no-OS-FatFS/FatFs_SPI/ff15/source
    lib/no-OS-FatFS/FatFs_SPI/sd_driver
    lib/no-OS-FatFS/FatFs_SPI/include
)

target_link_libraries(pico_rom_emulator
    pico_stdlib
    pico_multicore
    pico_cyw43_arch_lwip_poll
    hardware_spi
    hardware_uart
    hardware_gpio
    hardware_pio
    hardware_dma
    FatFs_SPI
)

pico_add_extra_outputs(pico_rom_emulator)
