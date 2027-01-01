//@ args: --run
// A value change dump of a design that runs on its compiled kernels (IEEE 1364-2005 18.2), read back and printed: registers, a vector of
// 80 bits, nets of logic, latches and tristates, a memory that is x until it is written, several alike instances, in the order of the declarations; a net that
// changes and changes back within a time step has no line; $dumpvars with levels: `deep` is not in it.
module leaf(input clk, input rst, input [3:0] d, output reg [3:0] q, output odd);
  wire deep = ^d;
  assign odd = q[0] ^ deep ^ deep;
  initial q = 7;
  always @(posedge clk) if (rst) q <= 0; else q <= q + d;
endmodule
module dut(input clk, input rst, input [3:0] d, output [79:0] w, output reg [7:0] held, inout [3:0] bus);
  reg [79:0] r; reg [7:0] mem [0:3]; reg [1:0] at;
  wire [3:0] q0, q1; wire [1:0] odd; wire [7:0] seen = mem[at];
  initial begin r = 80'h123456789abcdef; at = 2; end
  leaf a(clk, rst, d, q0, odd[0]), b(clk, rst, q0, q1, odd[1]);
  assign w = {r[40:0], r[79:41]} ^ {20{q1}};
  assign bus = odd[0] ? q1 : 4'bz;
  always @(posedge clk) if (rst) begin r <= 1; at <= 0; end else begin r <= {r[78:0], r[79] ^ r[37]}; at <= at + 1; mem[at] <= {q1, q0}; end
  reg [3:0] lo, hi; integer i;   // one loop variable for two blocks: the dump shows what the last one left
  always @(posedge clk) for (i = 0; i < 3; i = i + 1) lo[i] <= d[i];
  always @(posedge clk) for (i = 0; i < 4; i = i + 1) hi[i] <= lo[3 - i];
  always @* if (at[1]) held = r[7:0];
endmodule
module top;
  reg clk, rst; reg [3:0] d; wire [79:0] w; wire [7:0] held; tri1 [3:0] bus; reg [8*100:1] text; integer fd, k; real x; event e;
  dut u(clk, rst, d, w, held, bus);
  initial begin
    $dumpfile("digital_dump_kernels.vcd"); $dumpvars(2, top);
    clk = 0; rst = 1; d = 3; x = 0.5; repeat (2) begin #5 clk = 1; #5 clk = 0; end #1 rst = 0;
    repeat (9) begin #5 clk = 1; d = d + 5; #1 d = d + 1; x = x * 2; #4 clk = 0; end
    -> e; #1 $dumpoff;
    repeat (50) begin #5 clk = 1; #5 clk = 0; end
    #1 $dumpon;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 $dumpoff; $dumpflush;
    fd = $fopen("digital_dump_kernels.vcd", "r"); k = 0;
    while ($fgets(text, fd)) begin k = k + 1; if (k > 2) $write("%0s", text); end
    $display("%h %h %b", w, held, bus);
    $finish;
  end
endmodule
