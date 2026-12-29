//@ args: --run
// IEEE 1364-2005 9.3.2, 12.3.9: a net and the port it is joined to are one net even if their ranges run in opposite
// directions; a select is read with the range of the name it is written with.
module sub(output [0:3] y, output [7:4] z, inout [0:3] b);
  assign y = 4'b0001;
  assign z[7] = 1'b1, z[6:4] = 3'b001;
  assign b[0] = 1'b1;
endmodule
module top;
  wire [3:0] m, n;
  wire [4:1] c;
  sub u(m, n, c);
  assign c[1] = 1'b0;
  initial begin
    #1 $display("%b %b (0001 1001)", m, n);
    $display("%b %b (1zz0 1zz0)", c, u.b);
    force u.y[0] = 1'b1;
    force u.z[6] = 1'b1;
    force u.b[1:2] = 2'b01;
    #1 $display("%b %b (1001 1001)", m, u.y);
    $display("%b %b (1101 1101)", n, u.z);
    $display("%b %b (1010 1010)", c, u.b);
    release u.y[0];
    release u.z[6];
    release u.b[1:2];
    #1 $display("%b %b %b (0001 1001 1zz0)", m, n, c);
    force m[3] = 1'b1;
    #1 $display("%b (1001)", u.y);
  end
endmodule
