//@ args: --run --std=1364-2005
// Arrays of tristate gates that share a bus: bits side by side whose gates have the same enables are resolved as one
// value. Not so where an enable differs, an array covers a part or stands the other way round. Enables and data are x
// and z now and then, two drivers fight, and some nets are pulled.
module gates #(parameter ME = 0) (input clk, input [2:0] at, input quiet, inout [7:0] bus, inout [7:0] low,
                                  inout [7:0] part, output reg [7:0] seen);
  reg [7:0] r; reg one; wire on = at == ME;
  bufif1 g[7:0](bus, r, on);
  notif0 h[7:0](low, r, quiet | ~on);
  bufif1 p[0:3](part[5:2], {r[0], r[7:5]}, on);
  bufif1 s[1:0](part[1:0], one, {on, on & ~quiet});
  initial begin r = ME * 37 + 1; one = ME; end
  always @(posedge clk) begin
    seen <= bus ^ low ^ part;
    r <= {r[6:0], r[7] ^ r[2]}; one <= r[3];
  end
endmodule

module top;
  reg clk, quiet; reg [2:0] at; wire [7:0] bus; tri1 [7:0] low; tri0 [7:0] part; wire [7:0] seen [0:4]; integer k;
  genvar i;
  generate for (i = 0; i < 5; i = i + 1) begin : d
    gates #(.ME(i)) u(clk, at, quiet, bus, low, part, seen[i]);
  end endgenerate
  bufif1 other[7:0](bus, {8{clk}}, at == 6);
  initial begin
    clk = 0; quiet = 0; at = 0;
    for (k = 0; k < 40; k = k + 1) begin
      #5 clk = 1; #1 at = k; quiet = k % 7 == 3;
      if (k == 13) at = 3'bx01;
      if (k == 17) quiet = 1'bx;
      if (k == 23) at = 3'b0z1;
      if (k == 29) force d[2].u.on = 1;
      if (k == 33) release d[2].u.on;
      #4 clk = 0; #1 $display("%0d %b %b %b %h %h %h", k, bus, low, part, seen[0], seen[2], seen[4]);
    end
  end
endmodule
