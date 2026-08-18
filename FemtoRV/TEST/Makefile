SIM ?= icarus
WAVES = 1

SRC_DIR = ../RTL/DEVICES
LIB_DIR = ../lib/ps2-controller-lib

# Default target: PS2 decoder
# Override with: make MODULE=ic_tb TOPLEVEL=InterruptController
# Or use convenience targets below

# PS2 decoder (default)
ifeq ($(MODULE),line_buffer_tb)
  VERILOG_SOURCES = ../RTL/SDRAM/video_line_buffer.v
  TOPLEVEL := video_line_buffer
else ifeq ($(MODULE),gpu_fb_tb)
  VERILOG_SOURCES = ../RTL/SDRAM/video_line_fifo.v
  TOPLEVEL := video_line_fifo
else ifeq ($(MODULE),video_fetch_tb)
  VERILOG_SOURCES = video_fetch_wrapper.v ../RTL/SDRAM/muchtoremember_burst.v ../RTL/SDRAM/sdram_arbiter.v ../RTL/SDRAM/video_fetch_engine.v ../RTL/SDRAM/video_line_fifo.v
  TOPLEVEL := video_fetch_wrapper
else ifeq ($(MODULE),sdram_burst_tb)
  VERILOG_SOURCES = sdram_burst_wrapper.v ../RTL/SDRAM/muchtoremember_burst.v
  TOPLEVEL := sdram_burst_wrapper
else ifeq ($(MODULE),spi_slave_tb)
  VERILOG_SOURCES = spi_slave_tb_wrapper.v $(SRC_DIR)/spi_slave_loader.v
  TOPLEVEL := spi_slave_tb_wrapper
else ifeq ($(MODULE),ic_tb)
  VERILOG_SOURCES = $(SRC_DIR)/InterruptController.v
  TOPLEVEL := InterruptController
else ifeq ($(MODULE),timer_tb)
  VERILOG_SOURCES = $(SRC_DIR)/timer.v
  TOPLEVEL := ClockTimer
else ifeq ($(MODULE),usb_phy_tb)
  VERILOG_SOURCES = $(SRC_DIR)/usb/usb_phy.v
  TOPLEVEL := usb_phy
else
  VERILOG_SOURCES = $(SRC_DIR)/PS2Decoder.v
  COMPILE_ARGS += -I$(LIB_DIR) -I..
  TOPLEVEL := ps2_decoder_device
  MODULE ?= ps2dec_tb
endif

include $(shell cocotb-config --makefiles)/Makefile.sim

# Convenience targets
.PHONY: test-ps2 test-ic test-timer test-all clean-sim

test-ps2:
	$(MAKE) MODULE=ps2dec_tb SIM=$(SIM)

test-ic:
	$(MAKE) MODULE=ic_tb SIM=$(SIM)

test-timer:
	$(MAKE) MODULE=timer_tb SIM=$(SIM)

test-video-fetch:
	$(MAKE) MODULE=video_fetch_tb SIM=$(SIM)

test-sdram-burst:
	$(MAKE) MODULE=sdram_burst_tb SIM=$(SIM)

test-spi-slave:
	$(MAKE) MODULE=spi_slave_tb SIM=$(SIM)

test-usb-phy:
	$(MAKE) MODULE=usb_phy_tb SIM=$(SIM)

test-all: clean-sim
	$(MAKE) test-ic
	$(MAKE) clean-sim
	$(MAKE) test-timer
	$(MAKE) clean-sim
	$(MAKE) test-ps2

clean-sim:
	rm -rf sim_build results.xml __pycache__
