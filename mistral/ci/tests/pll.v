// A PLL (pmnmalo/Silinx#9219): the board's 50 MHz to 25 MHz, the configuration Quartus Prime 17.0.2 compiles to M 12,
// N 2 and a counter of 12 (tests/pll/cases.txt's a1 pll0), a counter on its clock and locked on a LED.
// rbf: ^s FPLL\.\d+\.\d+:CLKIN_0_SRC 4$
// rbf: ^s FPLL\.\d+\.\d+:M_CNT_HI_DIV_SETTING 0?6$
// rbf: ^s FPLL\.\d+\.\d+:M_CNT_LO_DIV_SETTING 0?6$
// rbf: ^s FPLL\.\d+\.\d+:DPRIO0_CNT_HI_DIV\.6 0?6$
// rbf: ^s FPLL\.\d+\.\d+:DPRIO0_CNT_LO_DIV\.6 0?6$
// rbf: ^s FPLL\.\d+\.\d+:BWCTRL 7$
// rbf: ^s FPLL\.\d+\.\d+:CP_CURRENT 1$
// rbf: ^s FPLL\.\d+\.\d+:C6_COUT_EN 1$
// rbf: ^s FPLL\.\d+\.\d+:FPLL_ENABLE 1$
// rbf: ^s FPLL\.{auxbg}:PL_AUX_BG_POWERDOWN 1$
// (the counter C6's input of a clock mux: 14 of the sx120f's horizontal one, 2 of the e50f's vertical one, 8 more in the bits)
// rbf: ^s CMUX(HG\.000\.035:INPUT_SEL\.2 (16|22)|VG\.021\.000:INPUT_SEL\.\d (0?a|10))$
module top(input clk, output [3:0] led);
  wire clk25, locked;
  altera_pll #(.reference_clock_frequency("50.0 MHz"), .number_of_clocks(1), .output_clock_frequency0("25.0 MHz"),
    .phase_shift0("0 ps"), .duty_cycle0(50), .operation_mode("direct"), .fractional_vco_multiplier("false"))
    pll (.refclk(clk), .rst(1'b0), .outclk(clk25), .locked(locked));
  reg [26:0] count = 0;
  always @(posedge clk25) count <= count + 1;
  assign led = {locked, count[26:24]};
endmodule
