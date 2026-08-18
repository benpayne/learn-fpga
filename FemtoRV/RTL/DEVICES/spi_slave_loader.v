// spi_slave_loader.v — SPI slave loader for Pico W → shared BRAM
//
// Ben Payne, 2026
//
// Sits between a Pico W SPI master and the dual-port shared BRAM.
// Deserializes SPI bytes, parses commands, and performs BRAM reads/writes.
// Also provides an IO register so the FemtoRV CPU can control READY and
// CMD_IRQ pins visible to the Pico.
//
// SPI Protocol  (Mode 0, CPOL=0 CPHA=0, MSB-first, up to 10 MHz):
//   0x01  PING        — respond with 0xA5 on MISO immediately after opcode
//   0x02  WRITE_BRAM  — [0x02][addr_hi][addr_lo][data0..dataN]
//                       Little-endian 32-bit word packing, ends on CS_N high
//   0x03  READ_BRAM   — [0x03][addr_hi][addr_lo][len_hi][len_lo][dummy*N]
//                       FPGA drives MISO from byte 5 onward (little-endian)
//   0x04  STATUS      — [0x04][dummy*4]
//                       FPGA drives 4-byte status word on MISO bytes 1–4
//
// Clock domain: everything runs in the 25 MHz system clock domain.
// SPI inputs are double-flopped to cross from the asynchronous SPI domain.
//
// IO register (CPU side):
//   Write: [1]=cmd_irq_trigger (100-cycle pulse), [0]=ready value
//   Read:  [1]=pico_connected,                    [0]=ready_reg
//
// Target: ~250 LUTs, 0 additional BRAM.

module spi_slave_loader (
    input  wire        clk,           // 25 MHz system clock
    input  wire        resetn,        // Active-low reset

    // SPI pins (directly from Pico W)
    input  wire        spi_clk_pin,   // SPI clock from Pico
    input  wire        spi_mosi_pin,  // Data from Pico → FPGA
    output reg         spi_miso_pin,  // Data from FPGA → Pico
    input  wire        spi_cs_n_pin,  // Chip select, active low

    // Shared BRAM Port B — read/write
    output reg  [12:0] bram_addr,     // Word address for writes (8192 words = 32 KB)
    output reg  [31:0] bram_wr_data,  // Write data
    output reg  [ 3:0] bram_wr_sel,   // Byte lane enables (always 4'b1111 for word writes)
    output reg         bram_wr_en,    // Write strobe, active for exactly 1 clock cycle
    output reg  [12:0] bram_rd_addr,  // Read address (1-cycle registered read latency)
    input  wire [31:0] bram_rd_data,  // Read data, valid 1 cycle after bram_rd_addr

    // Status/control pins to Pico
    output wire        ready_pin,     // READY output to Pico W
    output wire        cmd_irq_pin,   // CMD_IRQ to Pico W (active-high ~100-cycle pulse)

    // CPU IO register interface (OR-chain style, same as other FemtoRV devices)
    input  wire        io_rstrb,
    input  wire        io_wstrb,
    input  wire        io_sel,
    input  wire [31:0] io_wdata,
    output wire [31:0] io_rdata
);

// ---------------------------------------------------------------------------
// 1. Two-FF synchronizers for SPI inputs
// ---------------------------------------------------------------------------

reg spi_clk_ff1,  spi_clk_ff2;
reg spi_mosi_ff1, spi_mosi_ff2;
reg spi_cs_n_ff1, spi_cs_n_ff2;

// Synchronized signals in the 25 MHz domain
wire spi_clk_sync  = spi_clk_ff2;
wire spi_mosi_sync = spi_mosi_ff2;
wire spi_cs_n_sync = spi_cs_n_ff2;

always @(posedge clk) begin
    // Stage 1
    spi_clk_ff1  <= spi_clk_pin;
    spi_mosi_ff1 <= spi_mosi_pin;
    spi_cs_n_ff1 <= spi_cs_n_pin;
    // Stage 2
    spi_clk_ff2  <= spi_clk_ff1;
    spi_mosi_ff2 <= spi_mosi_ff1;
    spi_cs_n_ff2 <= spi_cs_n_ff1;
end

// ---------------------------------------------------------------------------
// 2. Edge detection on synchronized SPI clock
// ---------------------------------------------------------------------------

reg spi_clk_prev;

always @(posedge clk)
    spi_clk_prev <= spi_clk_sync;

wire spi_clk_rise = ( spi_clk_sync & ~spi_clk_prev);  // MOSI sampled here
wire spi_clk_fall = (~spi_clk_sync &  spi_clk_prev);  // MISO shifted here

// CS_N edge detection — rising edge signals end of transaction
reg spi_cs_n_prev;
always @(posedge clk)
    spi_cs_n_prev <= spi_cs_n_sync;

wire spi_cs_deassert = ( spi_cs_n_sync & ~spi_cs_n_prev);  // CS_N went high
wire spi_cs_assert   = (~spi_cs_n_sync &  spi_cs_n_prev);  // CS_N went low

// ---------------------------------------------------------------------------
// 3. Bit counter + receive shift register
//    Shifts MOSI in MSB-first on every rising SPI clock edge.
// ---------------------------------------------------------------------------

reg [7:0] shift_reg;     // Incoming byte, built up MSB-first
reg [2:0] bit_count;     // Counts 0..7; wraps naturally
reg       rx_byte_valid; // Pulses high for 1 clock when a full byte arrives
reg [7:0] rx_byte;       // Latched complete byte

always @(posedge clk or negedge resetn) begin
    if (!resetn) begin
        shift_reg     <= 8'h00;
        bit_count     <= 3'd0;
        rx_byte_valid <= 1'b0;
        rx_byte       <= 8'h00;
    end else begin
        rx_byte_valid <= 1'b0;  // Default: no new byte

        if (spi_cs_n_sync) begin
            // CS deasserted — reset for next transaction
            bit_count <= 3'd0;
            shift_reg <= 8'h00;
        end else if (spi_clk_rise) begin
            // Shift MOSI in, MSB first
            shift_reg <= {shift_reg[6:0], spi_mosi_sync};
            if (bit_count == 3'd7) begin
                // Full byte received
                rx_byte       <= {shift_reg[6:0], spi_mosi_sync};
                rx_byte_valid <= 1'b1;
                bit_count     <= 3'd0;
            end else begin
                bit_count <= bit_count + 3'd1;
            end
        end
    end
end

// ---------------------------------------------------------------------------
// 4. MISO transmit shift register
//    Loaded by the FSM; MSB shifted out on every falling SPI clock edge.
// ---------------------------------------------------------------------------

reg [7:0] tx_shift_reg;   // Current byte being shifted out
reg [7:0] tx_next_byte;   // Next byte staged by FSM
reg       tx_load;        // FSM pulses this to load tx_next_byte into tx_shift_reg

always @(posedge clk or negedge resetn) begin
    if (!resetn) begin
        tx_shift_reg  <= 8'h00;
        spi_miso_pin  <= 1'b0;
    end else if (spi_cs_n_sync) begin
        // CS deasserted — hold MISO low (tri-state equivalent)
        spi_miso_pin <= 1'b0;
        tx_shift_reg <= 8'h00;
    end else if (tx_load) begin
        // Load new byte to transmit (happens synchronously with FSM)
        tx_shift_reg <= tx_next_byte;
        spi_miso_pin <= tx_next_byte[7];  // Pre-drive MSB immediately
    end else if (spi_clk_fall) begin
        // Shift out on falling edge so data is stable during next rising edge
        tx_shift_reg <= {tx_shift_reg[6:0], 1'b0};
        spi_miso_pin <= tx_shift_reg[6];  // Next bit to be sampled
    end
end

// ---------------------------------------------------------------------------
// 5. Command parser FSM
// ---------------------------------------------------------------------------

// FSM state encoding
localparam S_IDLE           = 4'd0;
localparam S_PING           = 4'd1;
localparam S_WRITE_ADDR_HI  = 4'd2;
localparam S_WRITE_ADDR_LO  = 4'd3;
localparam S_WRITE_DATA     = 4'd4;
localparam S_READ_ADDR_HI   = 4'd5;
localparam S_READ_ADDR_LO   = 4'd6;
localparam S_READ_LEN_HI    = 4'd7;
localparam S_READ_LEN_LO    = 4'd8;
localparam S_READ_DATA      = 4'd9;
localparam S_STATUS         = 4'd10;

// Command opcodes
localparam CMD_PING        = 8'h01;
localparam CMD_WRITE_BRAM  = 8'h02;
localparam CMD_READ_BRAM   = 8'h03;
localparam CMD_STATUS      = 8'h04;

reg [3:0]  fsm_state;

// WRITE path
reg [12:0] bram_write_addr;   // Current word write address
reg [31:0] word_buffer;       // Accumulates 4 bytes before writing
reg [ 1:0] byte_in_word;      // 0..3, which byte within current word

// READ path
reg [12:0] bram_read_addr;    // Current word read address
reg [15:0] read_length;       // Bytes remaining to send
reg [15:0] read_remain;       // Bytes remaining in current read
reg [31:0] read_word_buf;     // Latched word for read byte extraction
reg [ 1:0] byte_in_rword;     // 0..3, which byte within current read word
reg        rd_addr_valid;     // Read address has been issued, data incoming next cycle

// STATUS path
reg [31:0] status_word;       // 4-byte status snapshot
reg [ 1:0] status_byte_idx;   // Which byte of status to send next

// pico_connected flag — set on successful PING
reg        pico_connected;

// Status word definition: {30'b0, pico_connected, ready_reg}
// (ready_reg declared below in IO section; forward reference resolved in Verilog)
// We assemble the actual status word when entering CMD_STATUS.

always @(posedge clk or negedge resetn) begin
    if (!resetn) begin
        fsm_state       <= S_IDLE;
        bram_write_addr <= 13'd0;
        word_buffer     <= 32'd0;
        byte_in_word    <= 2'd0;
        bram_addr       <= 13'd0;
        bram_wr_data    <= 32'd0;
        bram_wr_sel     <= 4'b1111;
        bram_wr_en      <= 1'b0;
        bram_read_addr  <= 13'd0;
        bram_rd_addr    <= 13'd0;
        read_length     <= 16'd0;
        read_remain     <= 16'd0;
        read_word_buf   <= 32'd0;
        byte_in_rword   <= 2'd0;
        rd_addr_valid   <= 1'b0;
        status_word     <= 32'd0;
        status_byte_idx <= 2'd0;
        pico_connected  <= 1'b0;
        tx_next_byte    <= 8'h00;
        tx_load         <= 1'b0;
    end else begin
        // Default: deassert single-cycle strobes
        bram_wr_en <= 1'b0;
        tx_load    <= 1'b0;

        // CS_N going high resets the FSM at any point in a transaction
        if (spi_cs_deassert) begin
            // If we have a partial word buffer and bytes were received, flush it
            if (fsm_state == S_WRITE_DATA && byte_in_word != 2'd0) begin
                // Flush partial word — only written bytes are valid; upper bytes stay 0
                // We use bram_wr_sel to mask, but spec says word writes only.
                // Flush anyway so partial trailing data is committed.
                bram_addr    <= bram_write_addr;
                bram_wr_data <= word_buffer;
                bram_wr_sel  <= 4'b1111;
                bram_wr_en   <= 1'b1;
            end
            fsm_state      <= S_IDLE;
            byte_in_word   <= 2'd0;
            rd_addr_valid  <= 1'b0;

`ifdef BENCH
            if (fsm_state != S_IDLE)
                $display("[SPI] CS deasserted, state was %0d", fsm_state);
`endif
        end else if (rx_byte_valid) begin
            // New byte arrived — dispatch on current FSM state
            case (fsm_state)

                // ----------------------------------------------------------
                // IDLE: first byte after CS assert is the opcode
                // ----------------------------------------------------------
                S_IDLE: begin
                    case (rx_byte)
                        CMD_PING: begin
                            // Immediately queue 0xA5 for MISO output
                            tx_next_byte <= 8'hA5;
                            tx_load      <= 1'b1;
                            fsm_state    <= S_PING;
                            pico_connected <= 1'b1;
`ifdef BENCH
                            $display("[SPI] PING received");
`endif
                        end
                        CMD_WRITE_BRAM: begin
                            byte_in_word <= 2'd0;
                            fsm_state    <= S_WRITE_ADDR_HI;
`ifdef BENCH
                            $display("[SPI] WRITE_BRAM opcode");
`endif
                        end
                        CMD_READ_BRAM: begin
                            fsm_state <= S_READ_ADDR_HI;
`ifdef BENCH
                            $display("[SPI] READ_BRAM opcode");
`endif
                        end
                        CMD_STATUS: begin
                            // Assemble status snapshot now
                            // Bit 0 = ready_reg, bit 1 = pico_connected; upper bits 0
                            status_word     <= {30'b0, pico_connected, ready_reg};
                            status_byte_idx <= 2'd0;
                            // Queue byte 0 of status word immediately (bits [1:0] = flags)
                            tx_next_byte <= {6'b0, pico_connected, ready_reg};
                            tx_load      <= 1'b1;
                            fsm_state    <= S_STATUS;
`ifdef BENCH
                            $display("[SPI] STATUS opcode");
`endif
                        end
                        default: begin
                            // Unknown opcode — stay IDLE, MISO stays 0
`ifdef BENCH
                            $display("[SPI] Unknown opcode 0x%02X", rx_byte);
`endif
                        end
                    endcase
                end

                // ----------------------------------------------------------
                // PING: one dummy byte already queued; absorb any extra bytes
                // ----------------------------------------------------------
                S_PING: begin
                    // Nothing to do; 0xA5 already on MISO
                end

                // ----------------------------------------------------------
                // WRITE_BRAM — address bytes
                // ----------------------------------------------------------
                S_WRITE_ADDR_HI: begin
                    bram_write_addr[12:8] <= rx_byte[4:0];  // Only 13-bit addr
                    fsm_state             <= S_WRITE_ADDR_LO;
`ifdef BENCH
                    $display("[SPI] WRITE addr_hi=0x%02X", rx_byte);
`endif
                end
                S_WRITE_ADDR_LO: begin
                    bram_write_addr[7:0] <= rx_byte;
                    word_buffer          <= 32'd0;
                    byte_in_word         <= 2'd0;
                    fsm_state            <= S_WRITE_DATA;
`ifdef BENCH
                    $display("[SPI] WRITE addr_lo=0x%02X, full addr=0x%04X",
                             rx_byte, {bram_write_addr[12:8], rx_byte});
`endif
                end

                // ----------------------------------------------------------
                // WRITE_BRAM — data bytes (little-endian packing)
                // ----------------------------------------------------------
                S_WRITE_DATA: begin
                    // Pack incoming byte into word_buffer, little-endian
                    case (byte_in_word)
                        2'd0: word_buffer[ 7: 0] <= rx_byte;
                        2'd1: word_buffer[15: 8] <= rx_byte;
                        2'd2: word_buffer[23:16] <= rx_byte;
                        2'd3: word_buffer[31:24] <= rx_byte;
                    endcase

                    if (byte_in_word == 2'd3) begin
                        // Full word ready — write to BRAM
                        bram_addr    <= bram_write_addr;
                        bram_wr_data <= {rx_byte, word_buffer[23:0]};  // Insert byte 3
                        bram_wr_sel  <= 4'b1111;
                        bram_wr_en   <= 1'b1;
                        bram_write_addr <= bram_write_addr + 13'd1;
                        byte_in_word    <= 2'd0;
                        word_buffer     <= 32'd0;
`ifdef BENCH
                        $display("[SPI] BRAM write addr=0x%04X data=0x%08X",
                                 bram_write_addr,
                                 {rx_byte, word_buffer[23:0]});
`endif
                    end else begin
                        byte_in_word <= byte_in_word + 2'd1;
                    end
                end

                // ----------------------------------------------------------
                // READ_BRAM — address and length bytes
                // ----------------------------------------------------------
                S_READ_ADDR_HI: begin
                    bram_read_addr[12:8] <= rx_byte[4:0];
                    fsm_state            <= S_READ_ADDR_LO;
`ifdef BENCH
                    $display("[SPI] READ addr_hi=0x%02X", rx_byte);
`endif
                end
                S_READ_ADDR_LO: begin
                    bram_read_addr[7:0] <= rx_byte;
                    fsm_state           <= S_READ_LEN_HI;
`ifdef BENCH
                    $display("[SPI] READ addr_lo=0x%02X, full addr=0x%04X",
                             rx_byte, {bram_read_addr[12:8], rx_byte});
`endif
                end
                S_READ_LEN_HI: begin
                    read_length[15:8] <= rx_byte;
                    fsm_state         <= S_READ_LEN_LO;
                end
                S_READ_LEN_LO: begin
                    read_length[7:0] <= rx_byte;
                    read_remain      <= {read_length[15:8], rx_byte};
                    byte_in_rword    <= 2'd0;

                    if ({read_length[15:8], rx_byte} == 16'd0) begin
                        // Zero-length read — go back to IDLE
                        fsm_state <= S_IDLE;
                    end else begin
                        // Issue first BRAM read address now; data arrives next cycle.
                        // bram_read_addr[7:0] was registered in S_READ_ADDR_LO so it
                        // is fully valid here. Pre-fetch word 0.
                        bram_rd_addr  <= bram_read_addr;
                        rd_addr_valid <= 1'b1;
                        fsm_state     <= S_READ_DATA;
`ifdef BENCH
                        $display("[SPI] READ len=0x%04X from addr=0x%04X",
                                 {read_length[15:8], rx_byte}, bram_read_addr);
`endif
                    end
                end

                // ----------------------------------------------------------
                // READ_BRAM — data bytes (little-endian extraction)
                //   The Pico sends dummy bytes; we respond on MISO.
                //   On each rx_byte_valid we:
                //     1. Immediately queue the current read_byte_out on MISO
                //     2. Advance byte_in_rword; when it wraps to 0, increment
                //        bram_rd_addr so the next word is ready 1 cycle later.
                // ----------------------------------------------------------
                S_READ_DATA: begin
                    if (read_remain == 16'd0) begin
                        // All bytes sent; absorb any stray dummy bytes
                        fsm_state <= S_IDLE;
                    end else begin
                        // Latch word from BRAM on first byte of each word
                        // (bram_rd_data is registered and valid here because we
                        //  issued bram_rd_addr one cycle earlier)
                        if (byte_in_rword == 2'd0 && rd_addr_valid) begin
                            read_word_buf <= bram_rd_data;
                            rd_addr_valid <= 1'b0;
`ifdef BENCH
                            $display("[SPI] READ word latch addr=0x%04X data=0x%08X",
                                     bram_rd_addr, bram_rd_data);
`endif
                        end

                        // Queue the correct byte on MISO
                        // byte_in_rword selects: 0→[7:0], 1→[15:8], 2→[23:16], 3→[31:24]
                        // We use bram_rd_data here for byte 0 (just latched above) and
                        // read_word_buf for bytes 1–3 (latched from previous cycle).
                        tx_next_byte <= (byte_in_rword == 2'd0)
                                        ? bram_rd_data[7:0]
                                        : read_word_buf[{byte_in_rword, 3'b000} +: 8];
                        tx_load      <= 1'b1;

                        // Advance byte pointer
                        read_remain <= read_remain - 16'd1;
                        if (byte_in_rword == 2'd3) begin
                            // Moving to next word — issue read address 1 cycle ahead
                            bram_rd_addr  <= bram_rd_addr + 13'd1;
                            rd_addr_valid <= 1'b1;
                            byte_in_rword <= 2'd0;
                        end else begin
                            byte_in_rword <= byte_in_rword + 2'd1;
                        end
                    end
                end

                // ----------------------------------------------------------
                // STATUS — send 4-byte status word, little-endian (byte 0 first).
                //   Byte 0 ([7:0])   was queued when the opcode was decoded.
                //   On each subsequent dummy byte from the Pico we:
                //     • load the next byte of status_word onto MISO, and
                //     • advance status_byte_idx.
                //   status_byte_idx tracks which byte was LAST sent (0 after opcode).
                // ----------------------------------------------------------
                S_STATUS: begin
                    case (status_byte_idx)
                        2'd0: begin
                            // Byte 1 goes out now; byte 0 already on MISO
                            tx_next_byte    <= status_word[15:8];
                            tx_load         <= 1'b1;
                            status_byte_idx <= 2'd1;
                        end
                        2'd1: begin
                            tx_next_byte    <= status_word[23:16];
                            tx_load         <= 1'b1;
                            status_byte_idx <= 2'd2;
                        end
                        2'd2: begin
                            tx_next_byte    <= status_word[31:24];
                            tx_load         <= 1'b1;
                            status_byte_idx <= 2'd3;
                        end
                        2'd3: begin
                            // All 4 bytes sent; go idle
                            fsm_state <= S_IDLE;
                        end
                    endcase
                end

                default: fsm_state <= S_IDLE;
            endcase
        end // rx_byte_valid
    end
end

// ---------------------------------------------------------------------------
// 6. IO register — CPU side
// ---------------------------------------------------------------------------

reg        ready_reg;        // Mirrors READY pin; CPU writes to set/clear
reg [6:0]  cmd_irq_counter;  // Counts down ~100 cycles for CMD_IRQ pulse width
wire       cmd_irq_active = (cmd_irq_counter != 7'd0);

// IO read: OR-chain compatible — drive only when selected
assign io_rdata = (io_sel && io_rstrb)
                  ? {30'b0, pico_connected, ready_reg}
                  : 32'b0;

// IO write and pulse counter
always @(posedge clk or negedge resetn) begin
    if (!resetn) begin
        ready_reg       <= 1'b0;
        cmd_irq_counter <= 7'd0;
    end else begin
        // Pulse counter runs down naturally
        if (cmd_irq_active)
            cmd_irq_counter <= cmd_irq_counter - 7'd1;

        if (io_sel && io_wstrb) begin
            // Bit 0: set READY pin value
            ready_reg <= io_wdata[0];
            // Bit 1: trigger CMD_IRQ pulse (~100 cycles ≈ 4 µs at 25 MHz)
            if (io_wdata[1])
                cmd_irq_counter <= 7'd100;
`ifdef BENCH
            $display("[SPI_IO] CPU write: ready=%b cmd_irq_trigger=%b",
                     io_wdata[0], io_wdata[1]);
`endif
        end
    end
end

// ---------------------------------------------------------------------------
// 7. Output pin assignments
// ---------------------------------------------------------------------------

assign ready_pin   = ready_reg;
assign cmd_irq_pin = cmd_irq_active;

// ---------------------------------------------------------------------------
// 8. Unused bram_wr_sel default (word writes always use all 4 lanes)
// ---------------------------------------------------------------------------
// bram_wr_sel is driven to 4'b1111 every time bram_wr_en is asserted.
// It is left at whatever value it held between transactions (harmless since
// bram_wr_en is deasserted).

endmodule
