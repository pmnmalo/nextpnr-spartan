// A counter on the clock's falling edge (pmnmalo/Silinx#9218): its LAB's clock inverted, the clock select left on the clock
// routed. With Mistral's LAB and MLAB tables before Ravenslofty/mistral#24 the inversion set the select's bit instead, and
// the flip-flops had no clock; .github/workflows/mistral.yml checks the tables' fields where that fix put them.
// rbf: ^s LAB\.\d+\.\d+:CLK\d_INV(\.\d+)? 1$
module top(input clk, output [3:0] led);
  reg [25:0] count = 0;
  always @(negedge clk) count <= count + 1;
  assign led = count[25:22];
endmodule
