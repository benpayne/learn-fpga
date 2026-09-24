#!/usr/bin/env bash
#
# Build and flash without touching the BOOTSEL button.
#
#   ./flash.sh [clean]
#
# The trick: pico_stdio_usb enables PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE by
# default (SDK 2.0.0), so opening the CDC port at PICO_STDIO_USB_RESET_MAGIC_BAUD_RATE
# — 1200 — reboots the board into the bootloader. No button, and no root, which
# `picotool reboot -f -u` would need without a udev rule.
#
# Close any serial monitor first: minicom holding /dev/ttyACM0 will fight this,
# and two readers on that port produce dropped characters that look like a UART
# fault (see CLAUDE.md).
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
PORT="${PORT:-/dev/ttyACM0}"
MOUNT="${MOUNT:-/media/$USER/RPI-RP2}"
UF2="$HERE/build/pico_rom_emulator.uf2"

"$HERE/build.sh" "${1:-}" >/dev/null

if [ ! -d "$MOUNT" ]; then
    if [ -e "$PORT" ]; then
        echo "rebooting $PORT into BOOTSEL (1200 baud touch)"
        stty -F "$PORT" 1200 || true
    else
        echo "no $PORT and no $MOUNT — hold BOOTSEL and replug" >&2
        exit 1
    fi

    for _ in $(seq 1 20); do
        [ -d "$MOUNT" ] && break
        sleep 0.5
    done
fi

if [ ! -d "$MOUNT" ]; then
    echo "$MOUNT never appeared; is automount enabled?" >&2
    exit 1
fi

cp "$UF2" "$MOUNT/"
echo "flashed $(basename "$UF2")"

# The board reboots as soon as the UF2 lands, so the mount disappears on its own.
for _ in $(seq 1 20); do
    [ -e "$PORT" ] && { echo "back up on $PORT"; exit 0; }
    sleep 0.5
done
echo "flashed, but $PORT did not reappear — check the serial log" >&2
