// A pin's I/O settings nextpnr-mistral does not take (pmnmalo/Silinx#9320), each said in a warning and the pin built at the
// default, 3.3-V LVTTL 16 mA: an I/O standard of another voltage (sw[0], an input, and led[0]), a current that is not one of
// 3.3-V LVTTL (led[1], 12 mA) nor of 3.3-V LVCMOS (led[2], 8 mA). led[3] asks for its default, 16 mA: no warning.
// qsf: set_instance_assignment -name IO_STANDARD "2.5 V" -to sw[0]
// qsf: set_instance_assignment -name IO_STANDARD "1.8 V" -to led[0]
// qsf: set_instance_assignment -name CURRENT_STRENGTH_NEW 12MA -to led[1]
// qsf: set_instance_assignment -name IO_STANDARD "3.3-V LVCMOS" -to led[2]
// qsf: set_instance_assignment -name CURRENT_STRENGTH_NEW 8MA -to led[2]
// qsf: set_instance_assignment -name CURRENT_STRENGTH_NEW 16MA -to led[3]
// warning: IO_STANDARD '2.5V' is not applied
// warning: IO_STANDARD '1.8V' is not applied
// warning: CURRENT_STRENGTH_NEW 12MA of 3.3-V LVTTL is not applied
// warning: CURRENT_STRENGTH_NEW 8MA of 3.3-V LVCMOS is not applied
// rbf: ^s GPIO\.\d+\.\d+:USE_WEAK_PULLUP\.\d 0 ; {sw[0]}$
// rbf: ^s GPIO\.\d+\.\d+:DRIVE_STRENGTH\.\d V3P3_LVTTL_16MA_LVCMOS_2MA ; {led[0]}$
// rbf: ^s GPIO\.\d+\.\d+:DRIVE_STRENGTH\.\d V3P3_LVTTL_16MA_LVCMOS_2MA ; {led[1]}$
// rbf: ^s GPIO\.\d+\.\d+:DRIVE_STRENGTH\.\d V3P3_LVTTL_16MA_LVCMOS_2MA ; {led[2]}$
// rbf: ^s GPIO\.\d+\.\d+:DRIVE_STRENGTH\.\d V3P3_LVTTL_16MA_LVCMOS_2MA ; {led[3]}$
module top(input clk, input [3:0] sw, output [3:0] led);
  reg [27:0] count = 0;
  always @(posedge clk) count <= count + {24'd0, sw};
  assign led = count[27:24];
endmodule
