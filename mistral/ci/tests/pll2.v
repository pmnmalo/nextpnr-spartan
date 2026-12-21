// A PLL with two outputs (pmnmalo/Silinx#9219): 100 MHz and 25 MHz from the board's 50 MHz, one VCO, a counter on each
// clock, the PLL's reset from a switch. Two of the FPLL's counters enabled, two clock buffers on the PLL's outputs.
// boards: de10-nano
// elsewhere: PLLs are supported on the 5CSEBA6U23I7 only
// rbf: ^s FPLL\.\d+\.\d+:C6_COUT_EN 1$
// rbf: ^s FPLL\.\d+\.\d+:C7_COUT_EN 1$
// rbf: ^s FPLL\.\d+\.\d+:FPLL_ENABLE 1$
// rbf: ^s FPLL\.000\.073:PL_AUX_BG_POWERDOWN 1$
module top(input clk, input [3:0] sw, output [3:0] led);
  wire [1:0] clocks;
  wire locked;
  altera_pll #(.reference_clock_frequency("50.0 MHz"), .number_of_clocks(2), .output_clock_frequency0("100.0 MHz"),
    .output_clock_frequency1("25.0 MHz"), .phase_shift0("0 ps"), .phase_shift1("0 ps"), .duty_cycle0(50),
    .duty_cycle1(50), .operation_mode("direct"), .fractional_vco_multiplier("false"))
    pll (.refclk(clk), .rst(sw[0]), .outclk(clocks), .locked(locked));
  reg [28:0] fast = 0;
  reg [26:0] slow = 0;
  always @(posedge clocks[0]) fast <= fast + 1;
  always @(posedge clocks[1]) slow <= slow + 1;
  assign led = {locked, fast[28], slow[26], sw[1]};
endmodule
