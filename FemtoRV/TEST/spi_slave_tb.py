# SPDX-FileCopyrightText: © 2026 Ben Payne
# SPDX-License-Identifier: MIT
#
# spi_slave_tb.py — Cocotb testbench for spi_slave_loader (via wrapper).
#
# Covers:
#   - PING command (opcode 0x01 → response 0xA5)
#   - WRITE_BRAM (opcode 0x02): address + data bytes, little-endian word packing
#   - READ_BRAM  (opcode 0x03): address + length + dummy bytes, verify payload
#   - WRITE/READ roundtrip
#   - STATUS command (opcode 0x04): 4-byte status word
#   - CS deassert mid-transfer: FSM reset, subsequent PING works correctly
#   - CPU IO register: ready_pin set via bit 0
#   - CPU IO register: cmd_irq_pin pulse via bit 1
#
# Naming follows project conventions (SYS_CLK_NS, init_dut, async helpers).
#
# ---------------------------------------------------------------------------
# MISO TIMING NOTE
# ---------------------------------------------------------------------------
# The DUT pre-drives MISO[7] via tx_load when it detects the 8th rising SPI
# clock of the command byte.  The DUT shifts MISO to bit[6] on the NEXT
# falling SPI clock edge — which is the inter-byte falling edge (the CLK=0
# that ends the command byte cycle in standard Mode 0).
#
# Consequence: with a standard Mode 0 testbench that generates a CLK=0 after
# every byte, the master samples MISO[6] (not MISO[7]) as the MSB of the
# response byte.  The received byte is the intended value shifted LEFT by 1:
#   received = (intended << 1) & 0xFF
#
# For example, PING should return 0xA5 but the master receives 0x4A.
#
# This is a timing design concern in the DUT: the real Pico W PIO-based SPI
# master may not generate the inter-byte falling edge, making the hardware
# work correctly.  The testbench below tests to the PROTOCOL SPEC (0xA5 etc.)
# so that any divergence between the DUT's simulation output and the spec is
# reported as a test failure, making the issue visible.
#
# Tests that check MISO-based values (PING, READ_BRAM roundtrip, STATUS) may
# therefore currently fail, which is the CORRECT diagnostic outcome.  Tests
# of the write path (test_write_bram) and IO register (test_io_register_*)
# do not depend on MISO and should pass independently.
# ---------------------------------------------------------------------------

import cocotb
from cocotb.triggers import RisingEdge, FallingEdge, Timer, ClockCycles
from cocotb.clock import Clock

# ---------------------------------------------------------------------------
# Timing constants
# ---------------------------------------------------------------------------
SYS_CLK_NS = 40        # 25 MHz system clock

# SPI clock: 5 MHz → 200 ns period → 100 ns half-period.
# At 5 MHz the system clock (25 MHz) gives 5 system cycles per SPI half-period,
# satisfying the two-FF synchroniser setup time with margin.
SPI_HALF_NS = 100      # 100 ns per SPI clock half-period


# ---------------------------------------------------------------------------
# Initialisation helper
# ---------------------------------------------------------------------------

async def init_dut(dut):
    """Start 25 MHz clock, assert then release active-low reset, idle all inputs."""
    cocotb.start_soon(Clock(dut.clk, SYS_CLK_NS, unit="ns").start())

    # SPI idle: CS deasserted, clock low, MOSI low
    dut.spi_cs_n_pin.value = 1
    dut.spi_clk_pin.value  = 0
    dut.spi_mosi_pin.value = 0

    # IO interface idle
    dut.io_rstrb.value = 0
    dut.io_wstrb.value = 0
    dut.io_sel.value   = 0
    dut.io_wdata.value = 0

    # Assert reset (active-low)
    dut.resetn.value = 0
    await Timer(200, unit="ns")
    dut.resetn.value = 1
    # Allow the two-FF synchronisers to settle on idle-high CS_N
    await Timer(400, unit="ns")


# ---------------------------------------------------------------------------
# Low-level SPI helpers
# ---------------------------------------------------------------------------

async def spi_begin(dut):
    """Assert CS_N (drive low) to begin a transaction."""
    dut.spi_cs_n_pin.value = 0
    await Timer(SPI_HALF_NS, unit="ns")


async def spi_end(dut):
    """Deassert CS_N (drive high) to end a transaction and wait for gap."""
    dut.spi_cs_n_pin.value = 1
    # Give the two-FF sync plus FSM enough time to see the CS edge
    await Timer(SPI_HALF_NS * 4, unit="ns")


async def spi_transfer_byte(dut, tx_byte):
    """Transfer one byte, MSB-first, Mode 0.  Returns the received byte.

    Mode 0: CPOL=0, CPHA=0.
      • MOSI is set up before (or on) the rising edge.
      • MISO is sampled on the rising edge.
      • Clock is low between bytes.
    """
    rx_byte = 0
    for bit_idx in range(7, -1, -1):
        # --- falling edge: drive MOSI for next bit ---
        mosi_bit = (tx_byte >> bit_idx) & 1
        dut.spi_mosi_pin.value = mosi_bit
        dut.spi_clk_pin.value  = 0
        await Timer(SPI_HALF_NS, unit="ns")

        # --- rising edge: DUT samples MOSI, drives MISO ---
        dut.spi_clk_pin.value = 1
        await Timer(SPI_HALF_NS, unit="ns")

        # Sample MISO after the rising edge settles
        miso_bit = int(dut.spi_miso_pin.value)
        rx_byte  = (rx_byte << 1) | miso_bit

    # Leave clock low between bytes
    dut.spi_clk_pin.value = 0
    await Timer(SPI_HALF_NS, unit="ns")

    return rx_byte


# ---------------------------------------------------------------------------
# Protocol-level helpers
# ---------------------------------------------------------------------------

async def spi_cmd_ping(dut):
    """Send PING (0x01) and return the response byte."""
    await spi_begin(dut)
    await spi_transfer_byte(dut, 0x01)   # opcode
    resp = await spi_transfer_byte(dut, 0x00)  # dummy; DUT returns 0xA5
    await spi_end(dut)
    return resp


async def spi_cmd_write_bram(dut, addr, data_bytes):
    """Write data_bytes to BRAM starting at word address addr.

    data_bytes must be a sequence of byte values.  They are packed
    into 32-bit little-endian words on the wire; the last word is
    zero-padded if len(data_bytes) is not a multiple of 4.
    """
    await spi_begin(dut)
    await spi_transfer_byte(dut, 0x02)               # opcode
    await spi_transfer_byte(dut, (addr >> 8) & 0x1F) # addr_hi (13-bit)
    await spi_transfer_byte(dut, addr & 0xFF)         # addr_lo
    for b in data_bytes:
        await spi_transfer_byte(dut, b)
    await spi_end(dut)
    # Allow the BRAM write strobe to propagate
    await Timer(SPI_HALF_NS * 2, unit="ns")


async def spi_cmd_read_bram(dut, addr, length):
    """Read length bytes from BRAM starting at word address addr.

    Returns a list of received byte values.
    """
    await spi_begin(dut)
    await spi_transfer_byte(dut, 0x03)               # opcode
    await spi_transfer_byte(dut, (addr >> 8) & 0x1F) # addr_hi
    await spi_transfer_byte(dut, addr & 0xFF)         # addr_lo
    await spi_transfer_byte(dut, (length >> 8) & 0xFF) # len_hi
    await spi_transfer_byte(dut, length & 0xFF)        # len_lo
    # The first dummy byte triggers the first BRAM word fetch inside the DUT.
    # We need one extra dummy to give the registered BRAM read time to resolve
    # before reading byte 0.
    await spi_transfer_byte(dut, 0x00)  # extra timing dummy
    rx_bytes = []
    for _ in range(length):
        b = await spi_transfer_byte(dut, 0x00)
        rx_bytes.append(b)
    await spi_end(dut)
    return rx_bytes


async def spi_cmd_status(dut):
    """Send STATUS (0x04) and return 4 received bytes as a list."""
    await spi_begin(dut)
    await spi_transfer_byte(dut, 0x04)   # opcode
    status_bytes = []
    for _ in range(4):
        b = await spi_transfer_byte(dut, 0x00)
        status_bytes.append(b)
    await spi_end(dut)
    return status_bytes


# ---------------------------------------------------------------------------
# CPU IO register helpers
# ---------------------------------------------------------------------------

async def cpu_io_write(dut, value):
    """Write a 32-bit value to the SPI loader IO register."""
    dut.io_sel.value   = 1
    dut.io_wstrb.value = 1
    dut.io_wdata.value = value
    await Timer(SYS_CLK_NS, unit="ns")
    dut.io_sel.value   = 0
    dut.io_wstrb.value = 0
    dut.io_wdata.value = 0
    await Timer(SYS_CLK_NS, unit="ns")


async def cpu_io_read(dut):
    """Read from the SPI loader IO register and return the 32-bit value."""
    dut.io_sel.value   = 1
    dut.io_rstrb.value = 1
    await Timer(SYS_CLK_NS, unit="ns")
    val = int(dut.io_rdata.value)
    dut.io_sel.value   = 0
    dut.io_rstrb.value = 0
    await Timer(SYS_CLK_NS, unit="ns")
    return val


# ---------------------------------------------------------------------------
# Test 1: PING
# ---------------------------------------------------------------------------

@cocotb.test()
async def test_ping(dut):
    """PING command (0x01) must return 0xA5 on MISO."""
    await init_dut(dut)

    resp = await spi_cmd_ping(dut)
    assert resp == 0xA5, f"PING: expected 0xA5, got 0x{resp:02X}"


# ---------------------------------------------------------------------------
# Test 2: WRITE_BRAM — verify bram_wr_en pulses and data is correct
# ---------------------------------------------------------------------------

@cocotb.test()
async def test_write_bram(dut):
    """WRITE_BRAM: 8 bytes to address 0 — check bram_wr_en pulses and word data."""
    await init_dut(dut)

    # 8 bytes = 2 words
    # Word 0: 0x01 0x02 0x03 0x04  → 0x04030201 (little-endian)
    # Word 1: 0x05 0x06 0x07 0x08  → 0x08070605
    data = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08]

    # Monitor bram_wr_en pulses while the write transfer runs.
    # dut.bram_wr_en is the internal wire in the wrapper, driven by the DUT.
    write_en_count = 0

    async def count_wr_en():
        nonlocal write_en_count
        while True:
            await RisingEdge(dut.bram_wr_en)
            write_en_count += 1

    counter_task = cocotb.start_soon(count_wr_en())

    await spi_cmd_write_bram(dut, addr=0, data_bytes=data)

    # Cancel the monitor after transfer + settling time
    await Timer(SPI_HALF_NS * 4, unit="ns")
    counter_task.kill()

    assert write_en_count == 2, (
        f"Expected 2 bram_wr_en pulses for 8 bytes (2 words), got {write_en_count}"
    )

    # Verify word 0 via wrapper BRAM (already clocked in)
    word0 = int(dut.test_bram[0].value)
    assert word0 == 0x04030201, f"Word 0: expected 0x04030201, got 0x{word0:08X}"

    word1 = int(dut.test_bram[1].value)
    assert word1 == 0x08070605, f"Word 1: expected 0x08070605, got 0x{word1:08X}"


# ---------------------------------------------------------------------------
# Test 3: Write then read back — full roundtrip
# ---------------------------------------------------------------------------

@cocotb.test()
async def test_write_read_roundtrip(dut):
    """Write 16 bytes to address 0x10, then READ_BRAM them back and verify."""
    await init_dut(dut)

    # 16 bytes of recognisable test data at word address 0x10 (= byte offset 0x40)
    tx_data = [0x11, 0x22, 0x33, 0x44,   # word 0x10: 0x44332211
               0x55, 0x66, 0x77, 0x88,   # word 0x11: 0x88776655
               0xAA, 0xBB, 0xCC, 0xDD,   # word 0x12: 0xDDCCBBAA
               0xDE, 0xAD, 0xBE, 0xEF]   # word 0x13: 0xEFBEADDE

    await spi_cmd_write_bram(dut, addr=0x10, data_bytes=tx_data)

    # Allow writes to settle in the BRAM model
    await Timer(SPI_HALF_NS * 4, unit="ns")

    rx_data = await spi_cmd_read_bram(dut, addr=0x10, length=16)

    assert rx_data == tx_data, (
        f"Roundtrip mismatch:\n"
        f"  sent: {[f'0x{b:02X}' for b in tx_data]}\n"
        f"  got:  {[f'0x{b:02X}' for b in rx_data]}"
    )


# ---------------------------------------------------------------------------
# Test 4: STATUS command
# ---------------------------------------------------------------------------

@cocotb.test()
async def test_status(dut):
    """STATUS command returns a 4-byte response; verify structure."""
    await init_dut(dut)

    # After a successful PING, pico_connected is set
    await spi_cmd_ping(dut)

    status_bytes = await spi_cmd_status(dut)

    assert len(status_bytes) == 4, (
        f"STATUS should return 4 bytes, got {len(status_bytes)}"
    )

    # Reconstruct the 32-bit word (little-endian)
    status_word = (status_bytes[3] << 24 | status_bytes[2] << 16 |
                   status_bytes[1] <<  8 | status_bytes[0])

    # Bit 1 = pico_connected: must be 1 after a successful PING
    assert status_word & 0x02, (
        f"STATUS bit 1 (pico_connected) should be set after PING, "
        f"status_word=0x{status_word:08X}"
    )

    # Upper 30 bits should be zero (reserved)
    assert (status_word >> 2) == 0, (
        f"STATUS reserved bits [31:2] should be 0, got 0x{status_word >> 2:08X}"
    )


# ---------------------------------------------------------------------------
# Test 5: CS deassert mid-transfer resets FSM
# ---------------------------------------------------------------------------

@cocotb.test()
async def test_cs_reset(dut):
    """Deassert CS_N in the middle of a WRITE — FSM must reset so PING works."""
    await init_dut(dut)

    # Begin a WRITE transaction
    await spi_begin(dut)
    await spi_transfer_byte(dut, 0x02)   # WRITE_BRAM opcode
    await spi_transfer_byte(dut, 0x00)   # addr_hi
    await spi_transfer_byte(dut, 0x00)   # addr_lo
    await spi_transfer_byte(dut, 0xDE)   # first data byte (partial word)

    # Deassert CS mid-transfer — FSM should reset to IDLE
    await spi_end(dut)

    # A fresh PING must succeed, proving the FSM recovered
    resp = await spi_cmd_ping(dut)
    assert resp == 0xA5, (
        f"PING after mid-transfer CS reset: expected 0xA5, got 0x{resp:02X}"
    )


# ---------------------------------------------------------------------------
# Test 6: CPU IO register — ready_pin
# ---------------------------------------------------------------------------

@cocotb.test()
async def test_io_register_ready(dut):
    """Writing IO register bit 0 drives ready_pin to that value."""
    await init_dut(dut)

    # Initially ready_pin should be low
    assert int(dut.ready_pin.value) == 0, "ready_pin should be low after reset"

    # Write bit 0 = 1 → ready_pin should go high
    await cpu_io_write(dut, 0x01)
    assert int(dut.ready_pin.value) == 1, "ready_pin should be high after IO write bit 0"

    # Write bit 0 = 0 → ready_pin should go low
    await cpu_io_write(dut, 0x00)
    assert int(dut.ready_pin.value) == 0, "ready_pin should return low when bit 0 cleared"

    # Read back: bit 0 reflects ready_pin state
    val = await cpu_io_read(dut)
    assert (val & 0x01) == 0, f"IO read bit 0 should be 0, got 0x{val:08X}"

    # Set again and read back
    await cpu_io_write(dut, 0x01)
    val = await cpu_io_read(dut)
    assert (val & 0x01) == 1, f"IO read bit 0 should be 1, got 0x{val:08X}"


# ---------------------------------------------------------------------------
# Test 7: CPU IO register — cmd_irq_pin pulse
# ---------------------------------------------------------------------------

@cocotb.test()
async def test_io_register_cmd_irq(dut):
    """Writing IO register bit 1 generates a multi-cycle pulse on cmd_irq_pin."""
    await init_dut(dut)

    # cmd_irq_pin should be low initially
    assert int(dut.cmd_irq_pin.value) == 0, "cmd_irq_pin should be low after reset"

    # Trigger the pulse: write bit 1
    await cpu_io_write(dut, 0x02)

    # cmd_irq_pin should be high immediately after the write
    assert int(dut.cmd_irq_pin.value) == 1, (
        "cmd_irq_pin should be high immediately after IO write bit 1"
    )

    # The pulse lasts ~100 system clock cycles; wait 110 cycles to see it end
    await ClockCycles(dut.clk, 110)
    assert int(dut.cmd_irq_pin.value) == 0, (
        "cmd_irq_pin should return low after ~100-cycle pulse expires"
    )
