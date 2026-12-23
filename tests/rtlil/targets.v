//@ args: --emit=rtlil
// cosim: clean
// yosys: read_verilog loses all of `v[i -: n] <= ...` that begins below the vector (IEEE 1364-2005 5.2.1: the bits inside are written)
// Assignment targets: concatenations, constant and variable selects, in nets and variables.
// What falls outside a vector is not written.
module targets(input clk, input [7:0] a, input [3:0] i, output [3:0] hi, output [2:0] lo, output c,
               output reg [7:0] one = 0, output reg [9:2] part = 0, output reg [0:7] up = 0, output reg [6:0] split, output reg co, output reg [7:0] dec);
  assign {hi, c, lo} = a;
  always @(posedge clk) begin
    one[i] <= a[0];                  // one enable per bit
    part[i +: 3] <= a[2:0];          // overlapping positions: a mask
    up[i -: 2] <= a[7:6];
  end
  always @* begin
    {co, split} = a + i;
    dec = 0;
    dec[i[2:0]] = 1;
    dec[7:6] = dec[7:6] | a[1:0];
  end
endmodule
