//@ args: --run
// System tasks in clocked blocks: in every cycle, seldom, in a loop, in a task, with the values that the statements before them
// gave; $strobe at the end of the time step; $finish ends the run where it stands: the block after it does not print.
module unit #(parameter ME = 0) (input clk, input rst, input [15:0] s, output reg [15:0] acc);
  reg [7:0] tmp; reg [3:0] seen; integer i;
  task check(input [7:0] v); if (v == 8'h5a) $display("%0t %m value %h", $time, v); endtask
  always @(posedge clk)
    if (rst) begin acc <= ME; seen <= 0; end
    else begin
      tmp = s[7:0] ^ acc[7:0];
      acc <= {acc[14:0], acc[15]} + tmp;
      if (tmp[3:0] == ME) begin
        seen <= seen + 1;
        $display("%0t %m tmp %h acc %h seen %0d", $time, tmp, acc, seen);
        $strobe("%0t %m after %h %0d", $time, acc, seen);
      end
      for (i = 0; i < 3; i = i + 1) if (tmp[i * 2 +: 2] == 3 && s[15:12] == 1) $write("%0d:%b ", i, tmp);
      check(tmp);
    end
endmodule
module top;
  reg clk, rst; reg [15:0] s; wire [15:0] a, b; reg [9:0] cyc;
  unit #(1) u1(clk, rst, s, a);
  unit #(9) u2(clk, rst, s, b);
  always @(posedge clk) if (rst) begin s <= 16'hace1; cyc <= 0; end else begin s <= {s[14:0], s[15] ^ s[13] ^ s[12] ^ s[10]}; cyc <= cyc + 1; end
  always @(posedge clk) if (cyc == 90) begin $display("%0t done %h %h", $time, a, b); $finish; end
  always @(posedge clk) if (cyc >= 89) $display("%0t last %h", $time, s);
  initial begin
    clk = 0; rst = 1;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    forever begin #5 clk = 1; #5 clk = 0; end
  end
endmodule
