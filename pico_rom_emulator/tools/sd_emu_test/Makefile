# Host build of the SD card emulator's protocol state machine.
#
# sd_emu.c is deliberately free of Pico SDK dependencies so it can be tested
# here, where a failure takes a second to find instead of a logic analyser.

SRC_DIR := ../../src
CFLAGS  := -std=c11 -O1 -g -Wall -Wextra -Werror -I$(SRC_DIR)

sd_emu_test: sd_emu_test.c $(SRC_DIR)/sd_emu.c $(SRC_DIR)/sd_emu.h
	$(CC) $(CFLAGS) sd_emu_test.c $(SRC_DIR)/sd_emu.c -o $@

run: sd_emu_test
	./sd_emu_test

clean:
	rm -f sd_emu_test

.PHONY: run clean
