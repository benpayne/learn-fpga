include ../makefile.inc

# Override arch/abi -- boot stub uses rv32im (no FPU, no compressed)
STUB_ARCH = rv32im
STUB_ABI  = ilp32
STUB_CFLAGS = -Os -fno-builtin -nostdlib -march=$(STUB_ARCH) -mabi=$(STUB_ABI) -fno-pic -fno-stack-protector -Wl,--no-relax
STUB_ASFLAGS = -march=$(STUB_ARCH) -mabi=$(STUB_ABI)

all: spi_boot_stub.hex

spi_boot_stub.o: spi_boot_stub.S
	$(RVAS) $(STUB_ASFLAGS) $< -o $@

spi_boot_stub_c.o: spi_boot_stub.c
	$(RVGCC) $(STUB_CFLAGS) -c $< -o $@

spi_boot_stub.elf: spi_boot_stub.o spi_boot_stub_c.o
	$(RVLD) -m elf32lriscv -b elf32-littleriscv --no-relax -T spi_boot_stub.ld $^ -o $@ --print-memory-usage

spi_boot_stub.hex: spi_boot_stub.elf
	$(FIRMWARE_DIR)/TOOLS/firmware_words $< -ram 4096 -max_addr 4095 -out $@
	cp $@ $(FIRMWARE_DIR)/firmware.hex

clean:
	rm -f *.o *.elf *.hex *~
