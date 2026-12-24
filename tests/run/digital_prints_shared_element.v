//@ args: --run
// A process prints an element, at a variable index, of an array that shared logic makes and nobody else reads (habits 5119, 5274),
// and one of an array of which the processes use some elements alone (7276).
module cell_t(input clk, input rst, input [15:0] s, output reg [31:0] q);
  reg [7:0] a [0:2];
  reg [7:0] r;
  reg [15:0] t;
  reg [7:0] some [0:4];
  integer i;
  always @* begin
    for (i = 0; i < 3; i = i + 1) a[i] = (s >> i) + r * (i + 1);
    for (i = 0; i < 3; i = i + 1) a[i] = a[i] ^ (a[i] << 3) ^ (r >> i) ^ {r[3:0], s[7:4]};
  end
  always @(posedge clk or posedge rst) if (rst) r <= 1; else r <= r * 5 + a[1];
  always @(posedge clk) if (rst) t <= 0; else begin
    t <= t + a[1];
    some[2] <= t; some[4] <= some[2] + 1;
    if (s[3:0] == 9) $display("%0t %m some %h", $time, some[s[6:4]]);
    if (s[3:0] == 7) $display("%0t %m %h %h", $time, a[s[5:4] % 3], t);
  end
  always @(posedge clk) if (rst) q <= 0; else q <= {q[30:0], q[31]} ^ a[2] ^ t;
endmodule
module top;
  reg clk, rst; reg [15:0] s; wire [31:0] q [0:4];
  genvar g;
  generate for (g = 0; g < 5; g = g + 1) begin : u cell_t c(.clk(clk), .rst(rst), .s(s ^ (s << g)), .q(q[g])); end endgenerate
  always @(posedge clk) if (rst) s <= 16'hace1; else s <= {s[14:0], s[15] ^ s[13] ^ s[12] ^ s[10]};
  initial begin
    clk = 0; rst = 0; #1 rst = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    repeat (120) begin #5 clk = 1; #5 clk = 0; end
    $display("%h %h %h %h %h", q[0], q[1], q[2], q[3], q[4]);
    $finish;
  end
endmodule
