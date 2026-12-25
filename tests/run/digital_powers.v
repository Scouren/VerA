//@ args: --run
// `**` with every sign, zero, unknown bits and wide values (IEEE 1364-2005 5.1.5, Table 5-6), `$clog2` (17.11.1, here of values that change),
// and replications by zero, at either end of a concatenation and next to one another (5.1.14).
module top;
  reg clk; reg signed [7:0] x; reg signed [3:0] y; reg [7:0] u; reg [4:0] e; reg [39:0] w; integer i;
  reg signed [7:0] p; reg [7:0] pu, two; reg [31:0] big; reg [39:0] wide; reg [5:0] c, cw; reg [15:0] cube; reg signed [15:0] sq;
  parameter Z = 0, W = 8;
  reg [15:0] z0, z1, z2, z3; reg [8:0] ext;
  always @(posedge clk) begin
    p <= x ** y; pu <= u ** e; two <= 2 ** e; big <= 2 ** y; wide <= w ** e; c <= $clog2(u); cw <= $clog2(w); cube <= u ** 3; sq <= x ** 2;
    z0 <= {{Z{1'b1}}, u}; z1 <= {u, {Z{u}}}; z2 <= {{Z{u}}, {Z{1'b0}}, x}; z3 <= {u, {Z{x}}, x}; ext <= {{(W - 8){x[7]}}, x};
  end
  task turn; begin #5 clk = 1; #5 clk = 0; end endtask
  task show; $display("%d ** %d = %d, %d ** %d = %h, 2: %h %h, %h ** = %h, log %d %d, %h %h, %h %h %h %h %h", x, y, p, u, e, pu, two, big, w, wide, c, cw, cube, sq, z0, z1, z2, z3, ext); endtask
  initial begin
    clk = 0; x = 0; y = 0; u = 0; e = 0; w = 0; turn; show;
    for (i = 0; i < 60; i = i + 1) begin turn; if (i % 3 == 0) show; x = i % 5 - 2; y = i; u = i * 7; e = i * 3; w = {w[38:0], 1'b1} ^ i; end
    x = 1; y = -1; u = 1; turn; show; x = -1; turn; show; y = -2; u = 2; turn; show; x = 0; turn; show;    // the row below zero
    x = 8'b1x; turn; show; x = 3; y = 4'b0z01; u = 8'bx; turn; show;
    for (i = 0; i < 40; i = i + 1) begin x = i; y = 3; u = 128 + i; e = 1; w = 40'h8000000000 >> i; turn; end show;
    $finish;
  end
endmodule
