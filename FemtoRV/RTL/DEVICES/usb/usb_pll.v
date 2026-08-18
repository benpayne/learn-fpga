// USB PLL - Generate 48 MHz for USB full-speed from 25 MHz board oscillator
//
// Repurposes the system PLL (which was passing through 25 MHz unused).
// The CPU runs directly from the 25 MHz board oscillator with no PLL.
//
// PLL math:
//   f_VCO   = f_CLKI × CLKFB_DIV × CLKOP_DIV / CLKI_DIV
//           = 25 × 48 × 10 / 25 = 480 MHz  (valid: 400-800 MHz)
//   f_CLKOP = f_VCO / CLKOP_DIV = 480 / 10 = 48.000 MHz (exact)
//
// Not needed for low-speed USB (Phase 1) — the 25 MHz system clock
// with a phase accumulator is sufficient for 1.5 Mbps.
// Required for full-speed USB (Phase 2) — 12 Mbps needs tighter timing.

module usb_pll (
    input  wire clk_25mhz,     // Board oscillator input
    output wire clk_48mhz,     // USB full-speed clock output
    output wire locked          // PLL lock indicator
);

`ifdef SYNTHESIS

    (* ICP_CURRENT="12" *) (* LPF_RESISTOR="8" *)
    (* MFG_ENABLE_FILTEROPAMP="1" *) (* MFG_GMCREF_SEL="2" *)
    EHXPLLL #(
        .PLLRST_ENA       ("DISABLED"),
        .INTFB_WAKE        ("DISABLED"),
        .STDBY_ENABLE      ("DISABLED"),
        .DPHASE_SOURCE     ("DISABLED"),
        .OUTDIVIDER_MUXA   ("DIVA"),
        .OUTDIVIDER_MUXB   ("DIVB"),
        .OUTDIVIDER_MUXC   ("DIVC"),
        .OUTDIVIDER_MUXD   ("DIVD"),
        .CLKOP_ENABLE      ("ENABLED"),
        .CLKOP_DIV         (10),         // VCO / 10 = 48 MHz
        .CLKOP_CPHASE      (4),
        .CLKOP_FPHASE      (0),
        .CLKOS_ENABLE      ("DISABLED"),
        .CLKOS2_ENABLE     ("DISABLED"),
        .CLKOS3_ENABLE     ("DISABLED"),
        .FEEDBK_PATH       ("CLKOP"),
        .CLKFB_DIV         (48),         // Feedback divider
        .CLKI_DIV          (25)          // Input divider
        // VCO = 25 × 48 × 10 / 25 = 480 MHz
        // CLKOP = 480 / 10 = 48.000 MHz
    ) usb_pll_inst (
        .RST            (1'b0),
        .STDBY          (1'b0),
        .CLKI           (clk_25mhz),
        .CLKOP          (clk_48mhz),
        .CLKFB          (clk_48mhz),
        .CLKOS          (),
        .CLKOS2         (),
        .CLKOS3         (),
        .LOCK           (locked),
        .CLKINTFB       (),
        .PHASESEL0      (1'b0),
        .PHASESEL1      (1'b0),
        .PHASEDIR       (1'b0),
        .PHASESTEP      (1'b0),
        .PHASELOADREG   (1'b0),
        .PLLWAKESYNC    (1'b0),
        .ENCLKOP        (1'b0)
    );

`else
    // Simulation: just pass through (testbench provides the clock)
    assign clk_48mhz = clk_25mhz;
    assign locked = 1'b1;
`endif

endmodule
