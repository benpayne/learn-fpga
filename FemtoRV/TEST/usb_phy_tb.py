# SPDX-FileCopyrightText: © 2026 Ben Payne
# SPDX-License-Identifier: MIT
#
# USB PHY cocotb testbench
#
# Tests low-speed USB PHY: NRZI encoding/decoding, bit stuffing,
# SYNC detection, SE0/EOP handling, and byte-level TX/RX.

import cocotb
from cocotb.triggers import RisingEdge, Timer
from cocotb.clock import Clock

# 25 MHz system clock = 40ns period
CLK_PERIOD_NS = 40

# Low-speed: ~16.67 clocks per bit at 25 MHz
# Alternate 17/17/16 to average 16.67 (matches phase accumulator pattern)
CLOCKS_PER_BIT = 17  # Used for transition-to-bit conversion

# Bit time pattern: alternate to match phase accumulator (16,17,16,17...)
BIT_TIMES = [17, 16, 17, 17, 16, 17, 17, 16, 17, 17, 16, 17] * 10
_bit_idx = 0

def next_bit_time():
    """Get next bit duration in clocks, cycling through the pattern."""
    global _bit_idx
    t = BIT_TIMES[_bit_idx % len(BIT_TIMES)]
    _bit_idx += 1
    return t

def reset_bit_timing():
    """Reset bit timing index (call at start of each packet)."""
    global _bit_idx
    _bit_idx = 0


async def init_dut(dut):
    """Initialize DUT with clock and reset."""
    cocotb.start_soon(Clock(dut.clk, CLK_PERIOD_NS, units="ns").start())

    dut.rst.value = 1
    dut.dp_i.value = 0
    dut.dm_i.value = 0
    dut.tx_data.value = 0
    dut.tx_valid.value = 0
    dut.tx_sop.value = 0
    dut.tx_eop.value = 0

    for _ in range(10):
        await RisingEdge(dut.clk)
    dut.rst.value = 0
    for _ in range(5):
        await RisingEdge(dut.clk)


async def clocks(dut, n):
    """Wait for n rising edges."""
    for _ in range(n):
        await RisingEdge(dut.clk)


async def drive_j(dut, bit_times=1):
    """Drive J state (low-speed: D+=0, D-=1) for N bit times."""
    dut.dp_i.value = 0
    dut.dm_i.value = 1
    total = sum(next_bit_time() for _ in range(bit_times))
    await clocks(dut, total)


async def drive_k(dut, bit_times=1):
    """Drive K state (low-speed: D+=1, D-=0) for N bit times."""
    dut.dp_i.value = 1
    dut.dm_i.value = 0
    total = sum(next_bit_time() for _ in range(bit_times))
    await clocks(dut, total)


async def drive_se0(dut, bit_times=2):
    """Drive SE0 (both low) for N bit times."""
    dut.dp_i.value = 0
    dut.dm_i.value = 0
    total = sum(next_bit_time() for _ in range(bit_times))
    await clocks(dut, total)


async def send_usb_packet(dut, data_bytes):
    """
    Send a complete USB packet on the bus (as a device would).
    Includes SYNC + data (with bit stuffing) + EOP.
    """
    reset_bit_timing()

    # SYNC: KJKJKJKK
    await drive_k(dut)
    await drive_j(dut)
    await drive_k(dut)
    await drive_j(dut)
    await drive_k(dut)
    await drive_j(dut)
    await drive_k(dut)
    await drive_k(dut)  # Last K = 1-bit (no transition from K)

    # Data bytes: NRZI encoded with bit stuffing
    level = False  # After SYNC we're at K (level=0)
    ones_count = 1  # Last SYNC bit was 1

    for byte_val in data_bytes:
        for bit_idx in range(8):
            data_bit = (byte_val >> bit_idx) & 1

            # Bit stuffing: insert 0 after 6 ones
            if ones_count == 6:
                level = not level
                if level:
                    await drive_j(dut)
                else:
                    await drive_k(dut)
                ones_count = 0

            # Data bit
            if data_bit == 0:
                level = not level
                ones_count = 0
            else:
                ones_count += 1

            if level:
                await drive_j(dut)
            else:
                await drive_k(dut)

    # EOP: SE0 for 2 bit times, then J for 1 bit time
    await drive_se0(dut, 2)
    await drive_j(dut)


async def collect_tx_waveform(dut, timeout_clocks=3000):
    """
    Monitor tx_oe, dp_o, dm_o and record transitions.
    Returns list of (dp, dm, duration_clocks) tuples.
    """
    transitions = []
    prev_dp = -1
    prev_dm = -1
    duration = 0
    started = False

    for _ in range(timeout_clocks):
        await RisingEdge(dut.clk)

        if int(dut.tx_oe.value) == 1:
            started = True
            dp = int(dut.dp_o.value)
            dm = int(dut.dm_o.value)

            if dp == prev_dp and dm == prev_dm:
                duration += 1
            else:
                if prev_dp >= 0:
                    transitions.append((prev_dp, prev_dm, duration))
                prev_dp = dp
                prev_dm = dm
                duration = 1
        elif started:
            # TX finished
            if prev_dp >= 0:
                transitions.append((prev_dp, prev_dm, duration))
            break

    return transitions


def transitions_to_bits(transitions, clocks_per_bit=17):
    """
    Convert (dp, dm, duration) transitions to bit-level samples.
    Each transition's duration in clocks / clocks_per_bit = number of bits at that level.
    """
    samples = []
    for dp, dm, dur in transitions:
        num_bits = max(1, round(dur / clocks_per_bit))
        for _ in range(num_bits):
            samples.append((dp, dm))
    return samples


def decode_nrzi_ls(samples):
    """
    Decode (dp, dm) samples to data bits via NRZI for low-speed.
    Low-speed: J=(0,1), K=(1,0).
    Returns list of decoded bits.
    """
    bits = []
    prev_j = None

    for dp, dm in samples:
        if dp == 0 and dm == 0:
            break  # SE0

        is_j = (dp == 0 and dm == 1)

        if prev_j is not None:
            bits.append(1 if is_j == prev_j else 0)
        prev_j = is_j

    return bits


def remove_stuff_bits(bits):
    """Remove bit-stuffing from a decoded bit stream."""
    result = []
    ones = 0
    for bit in bits:
        if ones == 6:
            ones = 0
            continue  # Discard stuff bit
        result.append(bit)
        ones = ones + 1 if bit == 1 else 0
    return result


def bits_to_bytes(bits):
    """Convert bits (LSB first per byte) to bytes."""
    result = []
    for i in range(0, len(bits) - 7, 8):
        byte_val = 0
        for j in range(8):
            byte_val |= (bits[i + j] << j)
        result.append(byte_val)
    return result


# =========================================================================
# Tests
# =========================================================================

@cocotb.test()
async def test_line_state_detection(dut):
    """Test that J, K, SE0, SE1 states are correctly detected."""
    await init_dut(dut)

    # J state (low-speed): D+=0, D-=1
    dut.dp_i.value = 0
    dut.dm_i.value = 1
    await clocks(dut, 5)
    assert dut.line_j.value == 1, "Expected J"
    assert dut.line_k.value == 0

    # K state: D+=1, D-=0
    dut.dp_i.value = 1
    dut.dm_i.value = 0
    await clocks(dut, 5)
    assert dut.line_k.value == 1, "Expected K"
    assert dut.line_j.value == 0

    # SE0: both low
    dut.dp_i.value = 0
    dut.dm_i.value = 0
    await clocks(dut, 5)
    assert dut.line_se0.value == 1, "Expected SE0"

    # SE1: both high
    dut.dp_i.value = 1
    dut.dm_i.value = 1
    await clocks(dut, 5)
    assert dut.line_se1.value == 1, "Expected SE1"

    dut._log.info("PASS: Line state detection")


@cocotb.test()
async def test_tx_sync_pattern(dut):
    """Verify TX outputs correct SYNC pattern (KJKJKJKK)."""
    await init_dut(dut)
    await drive_j(dut, 5)  # Idle

    # Start a single-byte packet
    dut.tx_data.value = 0x00
    dut.tx_valid.value = 1
    dut.tx_sop.value = 1
    dut.tx_eop.value = 1
    await RisingEdge(dut.clk)
    dut.tx_valid.value = 0
    dut.tx_sop.value = 0
    dut.tx_eop.value = 0

    # Collect transitions
    transitions = await collect_tx_waveform(dut)
    samples = transitions_to_bits(transitions)

    dut._log.info(f"TX transitions: {transitions}")
    dut._log.info(f"TX bits: {len(samples)} samples")

    assert len(samples) >= 8, f"Expected >=8 bits, got {len(samples)}"

    # SYNC on the wire: the PHY drives from J(idle), first NRZI 0-bit toggles to K
    # But tx_oe goes high at the same bit_tick as the first SYNC bit is driven.
    # First captured state may be the starting J or the first K depending on timing.
    # Verify we see the alternating KJKJ pattern (at least 6 alternations ending in KK)
    # Find the first K in samples
    first_k = None
    for i, (dp, dm) in enumerate(samples):
        if dp == 1 and dm == 0:  # K state
            first_k = i
            break

    assert first_k is not None, "No K state found in SYNC"
    # From first K, verify KJKJKJKK pattern
    expected_from_k = [(1,0), (0,1), (1,0), (0,1), (1,0), (0,1), (1,0), (1,0)]
    remaining = samples[first_k:]
    for i in range(min(8, len(remaining))):
        assert remaining[i] == expected_from_k[i], \
            f"SYNC bit {i} (from first K): expected {expected_from_k[i]}, got {remaining[i]}"

    dut._log.info("PASS: TX SYNC pattern")


@cocotb.test()
async def test_tx_data_encoding(dut):
    """Verify TX correctly NRZI-encodes a data byte."""
    await init_dut(dut)
    await drive_j(dut, 5)

    test_byte = 0xA5  # 10100101 — mix of 0s and 1s

    dut.tx_data.value = test_byte
    dut.tx_valid.value = 1
    dut.tx_sop.value = 1
    dut.tx_eop.value = 1
    await RisingEdge(dut.clk)
    dut.tx_valid.value = 0
    dut.tx_sop.value = 0
    dut.tx_eop.value = 0

    transitions = await collect_tx_waveform(dut)
    samples = transitions_to_bits(transitions)

    # Skip SYNC (8 bits), decode data portion
    data_samples = samples[8:]
    decoded = decode_nrzi_ls(data_samples)
    unstuffed = remove_stuff_bits(decoded)
    result = bits_to_bytes(unstuffed)

    dut._log.info(f"TX data samples: {len(data_samples)}")
    dut._log.info(f"Decoded bits: {decoded[:16]}")
    dut._log.info(f"Result bytes: {['0x%02X' % b for b in result]}")

    assert len(result) >= 1, "Expected at least 1 decoded byte"
    assert result[0] == test_byte, \
        f"Expected 0x{test_byte:02X}, got 0x{result[0]:02X}"

    dut._log.info("PASS: TX data encoding")


@cocotb.test()
async def test_rx_single_byte(dut):
    """Receive a single-byte packet and verify the byte."""
    await init_dut(dut)
    await drive_j(dut, 10)

    received = []

    async def monitor():
        while True:
            await RisingEdge(dut.clk)
            if dut.rx_valid.value == 1:
                received.append(int(dut.rx_data.value))

    mon = cocotb.start_soon(monitor())

    await send_usb_packet(dut, [0x4B])
    await drive_j(dut, 20)

    mon.kill()

    dut._log.info(f"RX received: {['0x%02X' % b for b in received]}")
    assert len(received) == 1, f"Expected 1 byte, got {len(received)}"
    assert received[0] == 0x4B, f"Expected 0x4B, got 0x{received[0]:02X}"

    dut._log.info("PASS: RX single byte")


@cocotb.test()
async def test_rx_multi_byte(dut):
    """Receive a multi-byte packet."""
    await init_dut(dut)
    await drive_j(dut, 10)

    received = []
    errors = 0

    async def monitor():
        nonlocal errors
        while True:
            await RisingEdge(dut.clk)
            if dut.rx_valid.value == 1:
                received.append(int(dut.rx_data.value))
            if dut.rx_error.value == 1:
                errors += 1

    mon = cocotb.start_soon(monitor())

    test_data = [0xE1, 0x05, 0xA3]
    await send_usb_packet(dut, test_data)
    await drive_j(dut, 30)

    mon.kill()

    dut._log.info(f"RX received: {['0x%02X' % b for b in received]}")
    dut._log.info(f"RX errors: {errors}")

    assert errors == 0, f"Got {errors} RX errors"
    assert len(received) == len(test_data), \
        f"Expected {len(test_data)} bytes, got {len(received)}"

    for i, (exp, got) in enumerate(zip(test_data, received)):
        assert got == exp, f"Byte {i}: expected 0x{exp:02X}, got 0x{got:02X}"

    dut._log.info("PASS: RX multi-byte")


@cocotb.test()
async def test_rx_bit_stuffing(dut):
    """Verify RX correctly removes stuff bits (0xFF has 8 ones)."""
    await init_dut(dut)
    await drive_j(dut, 10)

    received = []
    errors = 0

    async def monitor():
        nonlocal errors
        while True:
            await RisingEdge(dut.clk)
            if dut.rx_valid.value == 1:
                received.append(int(dut.rx_data.value))
            if dut.rx_error.value == 1:
                errors += 1

    mon = cocotb.start_soon(monitor())

    await send_usb_packet(dut, [0xFF])
    await drive_j(dut, 30)

    mon.kill()

    dut._log.info(f"RX with stuffing: {['0x%02X' % b for b in received]}")
    dut._log.info(f"RX errors: {errors}")

    assert errors == 0, f"Got {errors} RX errors"
    assert len(received) >= 1, "Expected at least 1 byte"
    assert received[0] == 0xFF, f"Expected 0xFF, got 0x{received[0]:02X}"

    dut._log.info("PASS: RX bit unstuffing")


@cocotb.test()
async def test_tx_bit_stuffing(dut):
    """Verify TX inserts stuff bits for 0xFF."""
    await init_dut(dut)
    await drive_j(dut, 5)

    dut.tx_data.value = 0xFF
    dut.tx_valid.value = 1
    dut.tx_sop.value = 1
    dut.tx_eop.value = 1
    await RisingEdge(dut.clk)
    dut.tx_valid.value = 0
    dut.tx_sop.value = 0
    dut.tx_eop.value = 0

    transitions = await collect_tx_waveform(dut)
    samples = transitions_to_bits(transitions)

    # After 8-bit SYNC, data should have >8 bits due to stuff bit
    data_samples = samples[8:]
    dut._log.info(f"Data portion: {len(data_samples)} bits (expect >8)")

    # For 0xFF: SYNC ends with stuff_count=1, then 8 more ones.
    # After 5 more ones (total 6), insert stuff bit. Then 3 more ones.
    # = 5 data + 1 stuff + 3 data = 9 bits minimum
    assert len(data_samples) > 8, \
        f"Expected >8 bits due to stuffing, got {len(data_samples)}"

    dut._log.info("PASS: TX bit stuffing")


@cocotb.test()
async def test_eop_ends_rx(dut):
    """Verify SE0 (EOP) correctly terminates packet reception."""
    await init_dut(dut)
    await drive_j(dut, 10)

    active_seen = False
    active_cleared = False

    async def monitor():
        nonlocal active_seen, active_cleared
        was_active = False
        while True:
            await RisingEdge(dut.clk)
            if dut.rx_active.value == 1:
                was_active = True
                active_seen = True
            if was_active and dut.rx_active.value == 0:
                active_cleared = True
                return

    mon = cocotb.start_soon(monitor())

    await send_usb_packet(dut, [0x4B])
    await drive_j(dut, 20)

    mon.kill()

    assert active_seen, "rx_active should have gone high during packet"
    assert active_cleared, "rx_active should have gone low after EOP"

    dut._log.info("PASS: EOP ends RX")


@cocotb.test()
async def test_connection_detection(dut):
    """Test device connection detection via sustained J state."""
    await init_dut(dut)

    # Bus floating (SE0)
    dut.dp_i.value = 0
    dut.dm_i.value = 0
    await clocks(dut, 100)
    assert dut.connected.value == 0, "Should not be connected"

    # Drive J state for >100us (connect threshold)
    dut.dp_i.value = 0
    dut.dm_i.value = 1
    await Timer(200, units="us")
    assert dut.connected.value == 1, "Should detect connection"

    dut._log.info("PASS: Connection detection")


@cocotb.test()
async def test_tx_two_byte_chain(dut):
    """Test TX byte chaining (two bytes in one packet)."""
    await init_dut(dut)
    await drive_j(dut, 5)

    # First byte with SOP
    dut.tx_data.value = 0xC3
    dut.tx_valid.value = 1
    dut.tx_sop.value = 1
    dut.tx_eop.value = 0
    await RisingEdge(dut.clk)
    dut.tx_valid.value = 0
    dut.tx_sop.value = 0

    # Wait for tx_ready
    for _ in range(500):
        await RisingEdge(dut.clk)
        if dut.tx_ready.value == 1:
            break

    assert dut.tx_ready.value == 1, "TX should be ready for next byte"

    # Second byte with EOP
    dut.tx_data.value = 0x55
    dut.tx_valid.value = 1
    dut.tx_eop.value = 1
    await RisingEdge(dut.clk)
    dut.tx_valid.value = 0
    dut.tx_eop.value = 0

    # Wait for completion
    for _ in range(1000):
        await RisingEdge(dut.clk)
        if dut.tx_oe.value == 0:
            break

    assert dut.tx_oe.value == 0, "TX should be done"

    dut._log.info("PASS: TX two-byte chain")
