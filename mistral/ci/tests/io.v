// A pin's I/O settings from the QSF (pmnmalo/Silinx#9320): the switches into a counter's LEDs, sw[0] with its weak pull-up, led[0]
// at 3.3-V LVTTL 4 mA, led[1] at the default 16 mA, led[2] at 3.3-V LVCMOS (2 mA), led[3] at 8 mA. Mistral's tables name 16 mA
// and LVCMOS 2 mA by one pattern, its name the GPIO block's variant's (16 mA on one, 8 mA on the other), and 8 mA by its own
// pattern on one variant only. A bonded pin's weak pull-up is on by default (mistral-cv leaves it out), an unused setting off.
// qsf: set_instance_assignment -name WEAK_PULL_UP_RESISTOR ON -to sw[0]
// qsf: set_instance_assignment -name CURRENT_STRENGTH_NEW 4MA -to led[0]
// qsf: set_instance_assignment -name IO_STANDARD "3.3-V LVCMOS" -to led[2]
// qsf: set_instance_assignment -name CURRENT_STRENGTH_NEW 8MA -to led[3]
// rbf-not: ^s GPIO\.\d+\.\d+:USE_WEAK_PULLUP\.\d 0 ; {sw[0]}$
// rbf: ^s GPIO\.\d+\.\d+:USE_WEAK_PULLUP\.\d 0 ; {sw[1]}$
// rbf: ^s GPIO\.\d+\.\d+:DRIVE_STRENGTH\.\d V3P3_LVTTL_4MA ; {led[0]}$
// rbf: ^s GPIO\.\d+\.\d+:DRIVE_STRENGTH\.\d V3P3_LVTTL_(16|8)MA_LVCMOS_2MA ; {led[1]}$
// rbf: ^s GPIO\.\d+\.\d+:DRIVE_STRENGTH\.\d V3P3_LVTTL_(16|8)MA_LVCMOS_2MA ; {led[2]}$
// rbf: ^s GPIO\.\d+\.\d+:DRIVE_STRENGTH\.\d V3P3_LVTTL_8MA(_LVCMOS_2MA)? ; {led[3]}$
module top(input clk, input [3:0] sw, output [3:0] led);
  reg [27:0] count = 0;
  always @(posedge clk) count <= count + {24'd0, sw};
  assign led = count[27:24];
endmodule
