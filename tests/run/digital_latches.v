//@ args: --run
// Latches and loops of the logic in a kernel: two phases, a chain that goes round through both, a gated clock whose enable a latch
// holds, gates that hold a bit, a latch that a register opens, one that nobody has opened yet, an enable that is unknown for a while.
module stage(input clk, input rst, input [15:0] d, input en, output [15:0] o, output reg [15:0] n);
  reg [15:0] m, l; reg ge; wire gclk = clk & ge;
  always @* if (!clk) m = rst ? 16'h5a : d + (l ^ 16'h11);
  always @* if (clk) l = m;
  always @* if (!clk) ge = en | rst;
  always @(posedge gclk) if (rst) n <= 0; else n <= {n[14:0], n[15]} + m;
  assign o = l;
endmodule
module dut(input clk, input rst, input [15:0] s, input set, input clear, input g, output [15:0] q, output q0, output [7:0] seen);
  wire [15:0] w [0:4], n [0:3];
  assign w[0] = s;
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin : st stage u(clk, rst, w[i], s[i * 3], w[i + 1], n[i]); end endgenerate
  wire q1; assign q0 = ~(clear | q1); assign q1 = ~(set | q0);       // two gates
  reg [7:0] late, part, c;
  always @(negedge clk) if (rst) c <= 0; else c <= c + 1;
  always @(c[6] or s) if (c[6]) late = s[7:0];                       // not open for the first 64 cycles
  always @* begin if (g) part[3:0] = c[3:0]; if (c[2] & ~clk) part[7:4] = s[3:0]; end
  assign seen = late ^ part;
  assign q = w[4] ^ n[0] ^ n[1] ^ n[2] ^ n[3] ^ {16{q0}};
endmodule
module top;
  reg clk, rst, set, clear, g; reg [15:0] s; wire [15:0] q; wire q0; wire [7:0] seen; integer i;
  dut u(clk, rst, s, set, clear, g, q, q0, seen);
  always @(posedge clk) if (rst) s <= 16'hace1; else s <= {s[14:0], s[15] ^ s[13] ^ s[12] ^ s[10]};
  initial begin
    clk = 0; rst = 1; set = 0; clear = 1; g = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 clear = 0; rst = 0; #1;
    for (i = 0; i < 150; i = i + 1) begin
      if (i % 11 == 3) begin set = 1; #1 set = 0; end
      if (i % 13 == 5) begin clear = 1; #1 clear = 0; end
      g = i == 90 ? 1'bx : i[2];
      #5 clk = 1; #5 clk = 0;
      if (i % 12 == 4 || i == 90) #1 $display("%0d %h %b %b", i, q, q0, seen);
    end
    repeat (100) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%h %b %b", q, q0, seen);
    $finish;
  end
endmodule
