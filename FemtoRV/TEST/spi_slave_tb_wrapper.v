// SPDX-FileCopyrightText: © 2026 Ben Payne
// SPDX-License-Identifier: MIT
//
// spi_slave_tb_wrapper.v — Test wrapper for spi_slave_loader.
//
// Instantiates the DUT alongside a small 256-word dual-port BRAM model so
// that cocotb can test BRAM read/write round-trips without needing the full
// femtosoc.v context.
//
// The BRAM model uses synchronous registered reads (1 cycle latency) matching
// the ECP5 DP16KD primitive behaviour that the real SoC uses.

module spi_slave_tb_wrapper (
    input  wire        clk,
    input  wire        resetn,
    input  wire        spi_clk_pin,
    input  wire        spi_mosi_pin,
    output wire        spi_miso_pin,
    input  wire        spi_cs_n_pin,
    output wire        ready_pin,
    output wire        cmd_irq_pin,
    input  wire        io_rstrb,
    input  wire        io_wstrb,
    input  wire        io_sel,
    input  wire [31:0] io_wdata,
    output wire [31:0] io_rdata
);

    // -----------------------------------------------------------------------
    // Internal BRAM wires
    // -----------------------------------------------------------------------
    wire [12:0] bram_wr_addr;
    wire [31:0] bram_wr_data;
    wire [ 3:0] bram_wr_sel;
    wire        bram_wr_en;
    wire [12:0] bram_rd_addr;
    wire [31:0] bram_rd_data;

    // -----------------------------------------------------------------------
    // Small test BRAM — 256 words (1 KB), synchronous registered read
    // -----------------------------------------------------------------------
    // Only the low 8 bits of the word address are used here, matching what
    // the testbench exercises.  The DUT generates full 13-bit addresses;
    // wrapping at 256 is fine for the small test vectors used.
    reg [31:0] test_bram [0:255];
    reg [31:0] bram_rd_data_reg;

    integer i;
    initial begin
        for (i = 0; i < 256; i = i + 1)
            test_bram[i] = 32'd0;
    end

    always @(posedge clk) begin
        // Byte-lane write
        if (bram_wr_en) begin
            if (bram_wr_sel[0]) test_bram[bram_wr_addr[7:0]][ 7: 0] <= bram_wr_data[ 7: 0];
            if (bram_wr_sel[1]) test_bram[bram_wr_addr[7:0]][15: 8] <= bram_wr_data[15: 8];
            if (bram_wr_sel[2]) test_bram[bram_wr_addr[7:0]][23:16] <= bram_wr_data[23:16];
            if (bram_wr_sel[3]) test_bram[bram_wr_addr[7:0]][31:24] <= bram_wr_data[31:24];
        end
        // Registered (1-cycle latency) read
        bram_rd_data_reg <= test_bram[bram_rd_addr[7:0]];
    end

    assign bram_rd_data = bram_rd_data_reg;

    // -----------------------------------------------------------------------
    // DUT
    // -----------------------------------------------------------------------
    spi_slave_loader dut (
        .clk           (clk),
        .resetn        (resetn),
        .spi_clk_pin   (spi_clk_pin),
        .spi_mosi_pin  (spi_mosi_pin),
        .spi_miso_pin  (spi_miso_pin),
        .spi_cs_n_pin  (spi_cs_n_pin),
        .bram_addr     (bram_wr_addr),
        .bram_wr_data  (bram_wr_data),
        .bram_wr_sel   (bram_wr_sel),
        .bram_wr_en    (bram_wr_en),
        .bram_rd_addr  (bram_rd_addr),
        .bram_rd_data  (bram_rd_data),
        .ready_pin     (ready_pin),
        .cmd_irq_pin   (cmd_irq_pin),
        .io_rstrb      (io_rstrb),
        .io_wstrb      (io_wstrb),
        .io_sel        (io_sel),
        .io_wdata      (io_wdata),
        .io_rdata      (io_rdata)
    );

endmodule
