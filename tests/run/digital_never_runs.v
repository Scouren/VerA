//@ args: --run
// `always` blocks that never run, or run once: a module that nobody connects, an input tied to a constant, logic whose
// input the bench writes in mid-run. Logic whose input has a value runs once at time 0 (digital_start_order.v); what a block that never runs writes is x
// (IEEE 1364-2005 9.9.1), and the clocked logic beside them goes on.
module unused(input [7:0] a, input ck, output reg [7:0] y, output reg [3:0] z);
  always @* case (a[1:0]) 0: y = a + 1; default: y = 0; endcase
  always @(posedge ck) begin z <= z + 1; $display("never"); end
endmodule
module cell_t(input clk, input rst, input tie, input [7:0] cfg, output reg [15:0] n, output [7:0] m, output [7:0] late);
  reg [7:0] mode, now;
  always @(tie) mode = tie ? 8'd3 : 8'd5;     // once
  always @(cfg) now = cfg + 1;                // runs when the bench first writes cfg
  assign m = mode;
  assign late = now;
  always @(posedge clk) if (rst) n <= 0; else n <= {n[14:0], n[15]} + 7;
endmodule
module top;
  reg clk, rst; reg [7:0] cfg; wire [15:0] n; wire [7:0] m, late, uy; wire [3:0] uz;
  reg [15:0] taken;
  cell_t c(clk, rst, 1'b0, cfg, n, m, late);
  unused u(.a(), .ck(1'b0), .y(uy), .z(uz));
  always @(posedge clk) if (rst) taken <= 0; else taken <= taken + late;
  initial begin
    clk = 0; rst = 1;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    #1 rst = 0;
    repeat (50) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %h %h %h %h %h %h", $time, n, m, late, uy, uz, taken);
    #1 cfg = 8'h20;
    #1 $display("%0t %h %h %h %h %h %h", $time, n, m, late, uy, uz, taken);
    rst = 1; #5 clk = 1; #5 clk = 0; #1 rst = 0;
    repeat (50) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %h %h %h %h %h %h", $time, n, m, late, uy, uz, taken);
    #1 cfg = 8'h30;
    repeat (3) begin #5 clk = 1; #5 clk = 0; $display("%0t %h %h", $time, late, taken); end
    $finish;
  end
endmodule
