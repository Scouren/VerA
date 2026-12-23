//@ args: --emit=rtlil
// cosim: clean
// Initial values: on registers and latches the attribute `init`; a variable that nothing else
// assigns is a constant. An initial block may compute.
module initial_values(input clk, input [3:0] d, output reg [3:0] a = 4'd9, output reg [3:0] b, output reg [7:0] c, output reg [3:0] part, output [7:0] k);
  reg [7:0] constant = 8'h3c;
  integer i;
  initial begin
    b = 1;
    repeat (3) b = b << 1;
    c = 0;
    for (i = 0; i < 8; i = i + 2) c[i] = 1;
    part[1:0] = 2'b10;                // the other bits start unknown
  end
  assign k = constant;
  always @(posedge clk) begin
    a <= a + d;
    b <= b ^ d;
    if (d[0]) c <= {c[6:0], c[7]};
    part <= d;
  end
endmodule
