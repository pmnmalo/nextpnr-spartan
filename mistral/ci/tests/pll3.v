// A PLL with eight outputs (pmnmalo/Silinx#9219, #9614): the most the DE0-CV's PIN_M9 reaches the global clocks with, four
// counters on the horizontal clock mux and four on the vertical one. 600 MHz by 4 to 20, of the frequencies of
// tests/pll/cases.txt's b1 pll0. PIN_V11 and PIN_AF14 reach PLLs with four.
// boards: de0-cv
// elsewhere: no FPLL left with clock buffers for its outputs
// rbf: ^s FPLL\.000\.000:FPLL_ENABLE 1$
// rbf: ^s FPLL\.{auxbg}:PL_AUX_BG_POWERDOWN 1$
// rbf: ^s FPLL\.000\.000:C0_COUT_EN 1$
// rbf: ^s FPLL\.000\.000:C1_COUT_EN 1$
// rbf: ^s FPLL\.000\.000:C2_COUT_EN 1$
// rbf: ^s FPLL\.000\.000:C3_COUT_EN 1$
// rbf: ^s FPLL\.000\.000:C5_COUT_EN 1$
// rbf: ^s FPLL\.000\.000:C6_COUT_EN 1$
// rbf: ^s FPLL\.000\.000:C7_COUT_EN 1$
// rbf: ^s FPLL\.000\.000:C8_COUT_EN 1$
module top(input clk, output [3:0] led);
  wire [7:0] c;
  wire locked;
  altera_pll #(.reference_clock_frequency("50.0 MHz"), .number_of_clocks(8), .operation_mode("direct"),
    .output_clock_frequency0("150.0 MHz"), .phase_shift0("0 ps"), .duty_cycle0(50),
    .output_clock_frequency1("120.0 MHz"), .phase_shift1("0 ps"), .duty_cycle1(50),
    .output_clock_frequency2("100.0 MHz"), .phase_shift2("0 ps"), .duty_cycle2(50),
    .output_clock_frequency3("75.0 MHz"), .phase_shift3("0 ps"), .duty_cycle3(50),
    .output_clock_frequency4("60.0 MHz"), .phase_shift4("0 ps"), .duty_cycle4(50),
    .output_clock_frequency5("50.0 MHz"), .phase_shift5("0 ps"), .duty_cycle5(50),
    .output_clock_frequency6("40.0 MHz"), .phase_shift6("0 ps"), .duty_cycle6(50),
    .output_clock_frequency7("30.0 MHz"), .phase_shift7("0 ps"), .duty_cycle7(50),
    .fractional_vco_multiplier("false"))
    pll (.refclk(clk), .rst(1'b0), .outclk(c), .locked(locked));
  wire [7:0] q;
  genvar i;
  generate for (i = 0; i < 8; i = i + 1) begin : g
    reg [5:0] n = 0;
    always @(posedge c[i]) n <= n + 1;
    assign q[i] = n[5];
  end endgenerate
  assign led = {locked, ^q[7:5], ^q[4:2], ^q[1:0]};
endmodule
