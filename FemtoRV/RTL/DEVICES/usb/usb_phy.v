// USB Low-Speed / Full-Speed PHY
//
// Handles the physical layer of USB signaling:
//   - NRZI encoding/decoding
//   - Bit stuffing (TX) and unstuffing (RX)
//   - Sync pattern detection (RX)
//   - SE0 / EOP detection
//   - Phase-accumulator bit timing (works at any system clock)
//   - J/K polarity handling for both speeds
//
// The module operates at the system clock (CLK_FREQ) and uses a phase
// accumulator to generate precise bit timing for either speed.
//
// Interface is byte-oriented: TX accepts bytes and handles serialization,
// RX outputs deserialized bytes with valid strobes.

module usb_phy #(
    parameter CLK_FREQ    = 25_000_000,  // System clock frequency (Hz)
    parameter LOW_SPEED   = 1            // 1 = low-speed (1.5M), 0 = full-speed (12M)
)(
    input  wire        clk,
    input  wire        rst,

    // D+/D- pin interface (directly connect to IO primitives)
    input  wire        dp_i,          // D+ input  (directly sampled)
    input  wire        dm_i,          // D- input  (directly sampled)
    output reg         dp_o,          // D+ output (directly driven)
    output reg         dm_o,          // D- output (directly driven)
    output reg         tx_oe,         // Output enable (active high = driving bus)

    // Transmit interface
    input  wire [7:0]  tx_data,       // Byte to transmit
    input  wire        tx_valid,      // Pulse: latch tx_data and send
    output reg         tx_ready,      // High when TX can accept a byte
    input  wire        tx_sop,        // Start of packet (send SYNC before first byte)
    input  wire        tx_eop,        // End of packet (send SE0 after last byte)

    // Receive interface
    output reg  [7:0]  rx_data,       // Received byte
    output reg         rx_valid,      // Pulse: rx_data is valid
    output reg         rx_active,     // High while receiving a packet
    output reg         rx_error,      // Pulse: receive error (bit stuff, etc.)

    // Line state
    output wire        line_j,        // J state detected
    output wire        line_k,        // K state detected
    output wire        line_se0,      // SE0 detected (both low)
    output wire        line_se1,      // SE1 detected (both high - error)
    output reg         connected      // Device connected (appropriate line pulled high)
);

    // =========================================================================
    // Bit rate configuration
    // =========================================================================

    localparam BIT_RATE = LOW_SPEED ? 1_500_000 : 12_000_000;

    // Phase accumulator increment for bit clock
    // bit_tick fires at BIT_RATE from CLK_FREQ
    localparam [31:0] BIT_INC  = ((64'(BIT_RATE) << 32) + CLK_FREQ/2) / CLK_FREQ;

    reg [31:0] bit_phase;
    wire       bit_tick;

    // Phase accumulator: overflow = tick at BIT_RATE
    always @(posedge clk) begin
        if (rst)
            bit_phase <= 0;
        else
            bit_phase <= bit_phase + BIT_INC;
    end

    assign bit_tick = (bit_phase + BIT_INC) < bit_phase;  // overflow detect

    // =========================================================================
    // Line state detection
    // =========================================================================

    // Synchronize D+/D- inputs (2-stage sync to avoid metastability)
    reg [1:0] dp_sync, dm_sync;
    wire dp_s = dp_sync[1];
    wire dm_s = dm_sync[1];

    always @(posedge clk) begin
        dp_sync <= {dp_sync[0], dp_i};
        dm_sync <= {dm_sync[0], dm_i};
    end

    // Line states differ between low-speed and full-speed
    // Low-speed:  J = D-=1,D+=0   K = D+=1,D-=0
    // Full-speed: J = D+=1,D-=0   K = D-=1,D+=0
    generate
        if (LOW_SPEED) begin : ls_states
            assign line_j   = (!dp_s &&  dm_s);
            assign line_k   = ( dp_s && !dm_s);
        end else begin : fs_states
            assign line_j   = ( dp_s && !dm_s);
            assign line_k   = (!dp_s &&  dm_s);
        end
    endgenerate

    assign line_se0 = (!dp_s && !dm_s);
    assign line_se1 = ( dp_s &&  dm_s);

    // Device connection detection
    // Low-speed device pulls D- high; full-speed device pulls D+ high
    // We detect J state persisting for a while as "connected"
    reg [15:0] connect_timer;
    localparam CONNECT_THRESH = CLK_FREQ / 10000;  // ~100us

    always @(posedge clk) begin
        if (rst) begin
            connected     <= 0;
            connect_timer <= 0;
        end else if (line_j && !tx_oe) begin
            if (connect_timer < CONNECT_THRESH)
                connect_timer <= connect_timer + 1;
            else
                connected <= 1;
        end else if (line_se0) begin
            connect_timer <= 0;
            // Don't clear connected on SE0 — that's normal during packets
        end else if (!line_j && !line_k && !line_se0) begin
            // Neither J nor K nor SE0 for a while = disconnected
            connect_timer <= 0;
            connected     <= 0;
        end
    end

    // =========================================================================
    // NRZI encoding (TX)
    // =========================================================================
    // NRZI: data 1 = no line change, data 0 = toggle line state
    // We track the current line level and toggle on 0-bits

    reg        tx_nrzi_level;  // Current NRZI line level (1=J, 0=K)

    function automatic [1:0] nrzi_drive;
        // Returns {dp_out, dm_out} for a given NRZI level
        input level;
        begin
            if (LOW_SPEED)
                nrzi_drive = level ? 2'b01 : 2'b10;  // J=D-high, K=D+high
            else
                nrzi_drive = level ? 2'b10 : 2'b01;  // J=D+high, K=D-high
        end
    endfunction

    // =========================================================================
    // NRZI decoding (RX)
    // =========================================================================
    // NRZI: if line state changed from previous bit → decoded 0
    //       if line state same as previous bit    → decoded 1

    reg        rx_nrzi_prev;   // Previous sampled line level

    wire       rx_line_level = line_j;  // Current line: J=1, K=0
    wire       rx_nrzi_bit   = (rx_line_level == rx_nrzi_prev) ? 1'b1 : 1'b0;

    // =========================================================================
    // Bit stuffing (TX)
    // =========================================================================
    // After 6 consecutive 1-bits, insert a 0-bit (which causes NRZI toggle)

    reg [2:0]  tx_stuff_count;
    reg        tx_stuff_bit;    // 1 = currently sending a stuff bit

    // =========================================================================
    // Bit unstuffing (RX)
    // =========================================================================
    // After 6 consecutive 1-bits, expect a 0-bit and discard it

    reg [2:0]  rx_stuff_count;
    wire       rx_stuff_bit = (rx_stuff_count == 6);  // Next bit is a stuff bit

    // =========================================================================
    // TX state machine
    // =========================================================================

    localparam TX_IDLE    = 0,
               TX_SYNC    = 1,
               TX_DATA    = 2,
               TX_STUFF   = 3,
               TX_EOP1    = 4,  // SE0 first bit time
               TX_EOP2    = 5,  // SE0 second bit time
               TX_EOP3    = 6;  // J state (idle) for one bit time

    reg [2:0]  tx_state;
    reg [7:0]  tx_shift;       // Shift register (LSB first)
    reg [2:0]  tx_bit_count;   // Bits sent in current byte
    reg [2:0]  tx_sync_count;  // Bits sent of SYNC pattern
    reg        tx_pending_eop; // EOP requested after current byte

    // Request latch: captures tx_valid pulse even if bit_tick hasn't fired
    reg        tx_req_pending;
    reg [7:0]  tx_req_data;
    reg        tx_req_sop;
    reg        tx_req_eop;

    always @(posedge clk) begin
        if (rst) begin
            tx_req_pending <= 0;
        end else if (tx_valid && tx_ready) begin
            tx_req_pending <= 1;
            tx_req_data    <= tx_data;
            tx_req_sop     <= tx_sop;
            tx_req_eop     <= tx_eop;
        end else if (bit_tick && tx_state == TX_IDLE && tx_req_pending && tx_req_sop) begin
            tx_req_pending <= 0;
        end else if (bit_tick && tx_state == TX_DATA && tx_req_pending) begin
            tx_req_pending <= 0;
        end
    end

    // SYNC pattern: KJKJKJKK (8 bits)
    // In NRZI encoding, SYNC = 8'b00000001 (7 zeros then 1)
    // The zeros cause 7 toggles (KJKJKJK) and the final 1 holds (K)
    localparam [7:0] SYNC_PATTERN = 8'b10000000;  // LSB first: 0,0,0,0,0,0,0,1

    always @(posedge clk) begin
        if (rst) begin
            tx_state      <= TX_IDLE;
            tx_oe         <= 0;
            tx_ready      <= 1;
            tx_nrzi_level <= 1;  // Idle = J
            tx_stuff_count <= 0;
            tx_stuff_bit  <= 0;
            tx_pending_eop <= 0;
            dp_o          <= LOW_SPEED ? 1'b0 : 1'b1;  // J state
            dm_o          <= LOW_SPEED ? 1'b1 : 1'b0;
        end else if (bit_tick) begin
            case (tx_state)
                TX_IDLE: begin
                    tx_oe  <= 0;
                    tx_ready <= 1;
                    tx_stuff_count <= 0;
                    // Drive J state when idle
                    {dp_o, dm_o} <= nrzi_drive(1);
                    tx_nrzi_level <= 1;

                    if (tx_req_pending && tx_req_sop) begin
                        tx_state     <= TX_SYNC;
                        tx_sync_count <= 0;
                        tx_shift     <= tx_req_data;
                        tx_oe        <= 1;
                        tx_ready     <= 0;
                        tx_pending_eop <= tx_req_eop;
                    end
                end

                TX_SYNC: begin
                    // Send SYNC pattern bit by bit
                    if (SYNC_PATTERN[tx_sync_count] == 1'b0) begin
                        // 0-bit: toggle NRZI level
                        tx_nrzi_level <= ~tx_nrzi_level;
                        {dp_o, dm_o}  <= nrzi_drive(~tx_nrzi_level);
                    end else begin
                        // 1-bit: keep level
                        {dp_o, dm_o}  <= nrzi_drive(tx_nrzi_level);
                    end

                    if (tx_sync_count == 7) begin
                        tx_state      <= TX_DATA;
                        tx_bit_count  <= 0;
                        tx_stuff_count <= 1;  // Last SYNC bit was 1
                    end else begin
                        tx_sync_count <= tx_sync_count + 1;
                    end
                end

                TX_DATA: begin
                    if (tx_stuff_count == 6) begin
                        // Insert stuff bit (forced 0 = toggle)
                        tx_nrzi_level  <= ~tx_nrzi_level;
                        {dp_o, dm_o}   <= nrzi_drive(~tx_nrzi_level);
                        tx_stuff_count <= 0;
                        // Don't advance bit_count — this is an extra bit
                    end else begin
                        // Normal data bit (LSB first)
                        if (tx_shift[0] == 1'b1) begin
                            // 1-bit: no toggle
                            {dp_o, dm_o}   <= nrzi_drive(tx_nrzi_level);
                            tx_stuff_count <= tx_stuff_count + 1;
                        end else begin
                            // 0-bit: toggle
                            tx_nrzi_level  <= ~tx_nrzi_level;
                            {dp_o, dm_o}   <= nrzi_drive(~tx_nrzi_level);
                            tx_stuff_count <= 0;
                        end

                        tx_shift     <= {1'b0, tx_shift[7:1]};
                        tx_bit_count <= tx_bit_count + 1;

                        if (tx_bit_count == 7) begin
                            // Byte complete
                            if (tx_pending_eop) begin
                                tx_state <= TX_EOP1;
                            end else if (tx_req_pending) begin
                                // Next byte already latched
                                tx_shift       <= tx_req_data;
                                tx_bit_count   <= 0;
                                tx_pending_eop <= tx_req_eop;
                            end else begin
                                tx_state <= TX_IDLE; // Underrun — abort
                            end
                        end
                    end
                end

                TX_EOP1: begin
                    // SE0 for 2 bit times
                    dp_o <= 0;
                    dm_o <= 0;
                    tx_state <= TX_EOP2;
                end

                TX_EOP2: begin
                    dp_o <= 0;
                    dm_o <= 0;
                    tx_state <= TX_EOP3;
                end

                TX_EOP3: begin
                    // J state for 1 bit time, then idle
                    {dp_o, dm_o}  <= nrzi_drive(1);
                    tx_nrzi_level <= 1;
                    tx_state      <= TX_IDLE;
                    tx_stuff_count <= 0;
                end

                default: tx_state <= TX_IDLE;
            endcase
        end
    end

    // =========================================================================
    // RX state machine
    // =========================================================================

    localparam RX_IDLE    = 0,
               RX_SYNC    = 1,
               RX_DATA    = 2,
               RX_EOP     = 3;

    reg [2:0]  rx_state;
    reg [7:0]  rx_shift;
    reg [2:0]  rx_bit_count;
    reg [2:0]  rx_sync_count;

    // RX bit sampling: count clocks since last edge, sample at midpoint.
    // At 25 MHz / 1.5 MHz = 16.67 clocks per bit. Sample at ~8 clocks after edge.
    // At 48 MHz / 12 MHz = 4.0 clocks per bit. Sample at ~2 clocks after edge.
    localparam [7:0] HALF_BIT_CLOCKS = CLK_FREQ / BIT_RATE / 2;
    localparam [7:0] FULL_BIT_CLOCKS = CLK_FREQ / BIT_RATE;

    reg [7:0]  rx_clk_count;     // Clocks since last edge or sample
    reg        rx_samp_valid;    // Pulse at sample point
    reg        rx_prev_level;    // Previous line level for edge detection

    always @(posedge clk) begin
        rx_samp_valid <= 0;

        if (rst) begin
            rx_clk_count <= 0;
            rx_prev_level <= 1;  // Idle J
        end else if (!tx_oe) begin
            // Edge detection: line level changed
            if (rx_line_level != rx_prev_level) begin
                rx_prev_level <= rx_line_level;
                rx_clk_count  <= 0;  // Resync to edge
            end else begin
                rx_clk_count <= rx_clk_count + 1;

                // Sample at midpoint of bit
                if (rx_clk_count == HALF_BIT_CLOCKS) begin
                    rx_samp_valid <= 1;
                end

                // Wrap counter to prevent overflow (free-running for bits with no edge)
                if (rx_clk_count == FULL_BIT_CLOCKS) begin
                    rx_clk_count <= 0;
                end
            end
        end
    end

    always @(posedge clk) begin
        rx_valid <= 0;
        rx_error <= 0;

        if (rst) begin
            rx_state       <= RX_IDLE;
            rx_active      <= 0;
            rx_stuff_count <= 0;
            rx_nrzi_prev   <= 1;  // Idle = J = level 1
            rx_data        <= 0;
            rx_shift       <= 0;
            rx_bit_count   <= 0;
        end else if (rx_samp_valid && !tx_oe) begin
            case (rx_state)
                RX_IDLE: begin
                    rx_active      <= 0;
                    rx_stuff_count <= 0;
                    rx_nrzi_prev   <= 1;

                    // Detect K state = start of SYNC
                    if (line_k) begin
                        rx_state     <= RX_SYNC;
                        rx_sync_count <= 1;  // First K detected
                        rx_nrzi_prev <= 0;   // K = level 0
                    end
                end

                RX_SYNC: begin
                    // SYNC = KJKJKJKK
                    // NRZI decoded: 0,0,0,0,0,0,0,1
                    // We look for the final two K states (the "1" bit)
                    if (rx_nrzi_bit == 1'b0) begin
                        // Still in the alternating part
                        rx_sync_count <= rx_sync_count + 1;
                        rx_nrzi_prev  <= rx_line_level;
                        if (rx_sync_count >= 8) begin
                            // Too many SYNC bits — error
                            rx_state <= RX_IDLE;
                            rx_error <= 1;
                        end
                    end else begin
                        // Got a 1-bit (no transition) — end of SYNC
                        if (rx_sync_count >= 2) begin
                            // Valid SYNC detected
                            rx_state       <= RX_DATA;
                            rx_active      <= 1;
                            rx_bit_count   <= 0;
                            rx_shift       <= 0;
                            rx_stuff_count <= 1;  // The final SYNC bit was 1
                            rx_nrzi_prev   <= rx_line_level;
                        end else begin
                            // Too few alternations — noise
                            rx_state <= RX_IDLE;
                        end
                    end
                end

                RX_DATA: begin
                    // Check for SE0 (EOP)
                    if (line_se0) begin
                        rx_state  <= RX_EOP;
                        rx_active <= 0;
                    end else begin
                        // Decode NRZI bit
                        rx_nrzi_prev <= rx_line_level;

                        if (rx_stuff_count == 6) begin
                            // This should be a stuff bit (0)
                            if (rx_nrzi_bit != 1'b0) begin
                                // Bit stuff error!
                                rx_error <= 1;
                                rx_state <= RX_IDLE;
                                rx_active <= 0;
                            end
                            rx_stuff_count <= 0;
                            // Don't shift — stuff bits are discarded
                        end else begin
                            // Normal data bit
                            rx_shift   <= {rx_nrzi_bit, rx_shift[7:1]};  // LSB first
                            rx_bit_count <= rx_bit_count + 1;

                            if (rx_nrzi_bit)
                                rx_stuff_count <= rx_stuff_count + 1;
                            else
                                rx_stuff_count <= 0;

                            if (rx_bit_count == 7) begin
                                // Full byte received
                                rx_data  <= {rx_nrzi_bit, rx_shift[7:1]};
                                rx_valid <= 1;
                                rx_bit_count <= 0;
                            end
                        end
                    end
                end

                RX_EOP: begin
                    // Wait for J state (return to idle)
                    if (line_j) begin
                        rx_state <= RX_IDLE;
                    end
                end

                default: rx_state <= RX_IDLE;
            endcase
        end else if (!rx_samp_valid && !tx_oe) begin
            // Check for SE0 outside of sample points too (for EOP detection)
            if (rx_state == RX_DATA && line_se0) begin
                rx_state  <= RX_EOP;
                rx_active <= 0;
            end
        end
    end

    // =========================================================================
    // Bus reset generation
    // =========================================================================
    // Drive SE0 for at least 10ms to reset a connected device.
    // Directly controlled from the TX interface: not implemented here,
    // the upper layer holds dp_o=0, dm_o=0, tx_oe=1 for the required time.

endmodule
