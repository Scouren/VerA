//@ args: --run
// A dump from the start shows the variables of functions and tasks (IEEE 1364-2005 18.1.2) while the kernels run: of one that a clocked
// block calls, one that an assignment calls, one that logic calls in either branch, and one that two blocks call in a module that is not dumped.
module dut(input clk, input rst, input [7:0] d, output reg [15:0] n, output [7:0] m, output reg [7:0] k, output reg [7:0] h);
  function [7:0] mix(input [7:0] a); reg [7:0] t; begin t = a ^ {a[3:0], 4'h5}; mix = t + 1; end endfunction
  function [7:0] turn(input [7:0] a); turn = {a[6:0], a[7]}; endfunction
  function [7:0] far(input [7:0] a); integer i; begin far = 0; for (i = 0; i < 8; i = i + 1) far[i] = a[7 - i]; end endfunction
  task add(input [7:0] a); reg [7:0] twice; begin twice = a << 1; n <= n + twice; end endtask
  assign m = mix(n[7:0]);
  always @* if (n[1]) h = far(n[15:8]); else h = far(d);
  always @(posedge clk) if (rst) n <= 0; else if (d[1]) add(m); else n <= {n[14:0], n[15]} + 7;
  always @(posedge clk) if (rst) k <= 1; else k <= turn(k) ^ d;
endmodule
module two(input clk, input [7:0] d, output reg [7:0] a, output reg [7:0] b);
  function [7:0] inc(input [7:0] x); inc = x + 1; endfunction
  initial begin a = 0; b = 0; end
  always @(posedge clk) if (d[0]) a <= inc(a);
  always @(posedge clk) b <= inc(b ^ d);
endmodule
module top;
  reg clk, rst; reg [7:0] d; wire [15:0] n; wire [7:0] m, k, h, a, b; integer i, f, c;
  dut u(clk, rst, d, n, m, k, h);
  two v(clk, d, a, b);
  initial begin
    $dumpfile("digital_dump_routines.vcd"); $dumpvars(0, u);
    clk = 0; rst = 1; d = 1;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    #1 rst = 0;
    for (i = 0; i < 12; i = i + 1) begin #5 clk = 1; #5 clk = 0; d = d + (i % 3 == 1); end
    $dumpflush;
    f = $fopen("digital_dump_routines.vcd", "r");
    c = $fgetc(f);
    begin : skip   // the date and the version
      forever begin if (c == "$") begin c = $fgetc(f); if (c == "t") disable skip; end c = $fgetc(f); end
    end
    $write("$");
    while (c != -1) begin $write("%c", c[7:0]); c = $fgetc(f); end
    $finish;
  end
endmodule
