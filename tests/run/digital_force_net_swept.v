//@ args: --run
// `force` of nets that continuous assignments drive in parts, of more than 64 bits, in an array and through a port, with other
// logic behind them; `assign` and `deassign` of a register that a clock writes too (IEEE 1364-2005 9.3.1, 9.3.2).
module pass(input [3:0] a, output [3:0] y); assign y = ~a; endmodule
module top;
  reg clk, clear; reg [7:0] a; reg [3:0] q; integer i;
  wire [7:0] w; assign w[7:4] = a[3:0]; assign w[3:0] = a[7:4];
  wire [99:0] wide = {a, 84'h123456789abcdef012345, a};
  wire [3:0] row [0:1]; assign row[0] = a[3:0]; assign row[1] = row[0] + 1;
  wire [3:0] y; pass p(w[3:0], y);
  wire hi = &w[7:4]; wire [7:0] folded = wide[99:92] ^ wide[7:0] ^ wide[60:53];
  always @(clear) if (clear) assign q = 0; else deassign q;
  always @(posedge clk) q <= q + 1;
  task show; $display("%0t a=%h w=%h y=%h hi=%b folded=%h row=%h%h q=%h", $time, a, w, y, hi, folded, row[0], row[1], q); endtask
  initial begin
    clk = 0; clear = 1; a = 8'h5a; #1 show; clear = 0;
    repeat (20) begin #5 clk = 1; #5 clk = 0; end #1 show;
    force w[5:2] = 4'hf; #1 show; a = 8'hc3; #1 show; force w = 8'hf0; #1 show; release w[7:6]; #1 show; release w; show; #1 show;
    force wide[95:58] = 0; #1 show; a = 8'h11; #1 show; release wide; show; #1 show;
    force row[1] = 4'h9; a = 8'h22; #1 show; release row[1]; show;
    force p.a = 4'h6; #1 show; release p.a; #1 show;
    clear = 1; #1 show; #4 clk = 1; #5 clk = 0; show; clear = 0; #1 show; #5 clk = 1; #5 clk = 0; show;
    repeat (20) begin #5 clk = 1; #5 clk = 0; end #1 show;
    $finish;
  end
endmodule
