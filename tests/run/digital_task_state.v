//@ args: --run
// Tasks that read registers they assign, call one another and leave themselves by `disable` (IEEE 1364-2005 10.2, 10.3), in clocked blocks.
module top;
  reg clk, rst; reg [7:0] y, z, last; reg [3:0] state; integer i;
  task add(input [7:0] a); y <= y + a; endtask
  task go(input [3:0] to); begin last <= {state, to}; state <= to; end endtask
  task step; begin
    if (y[7]) begin add(8'd3); disable step; end
    add({4'd0, state}); z <= z ^ y;
  end endtask
  always @(posedge clk)
    if (rst) begin y <= 0; z <= 1; state <= 0; last <= 0; end
    else case (state)
      0: begin add(8'd17); go(1); end
      1: begin step; if (y[2:0] == 5) go(2); end
      2: begin z <= {z[6:0], z[7]}; go(z[0] ? 3 : 1); end
      default: begin step; go(state + 1); end
    endcase
  initial begin
    clk = 0; rst = 1; repeat (2) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (i = 0; i < 300; i = i + 1) begin #5 clk = 1; #5 clk = 0; if (i % 30 < 3) $display("%0d %h %h %h %h", i, y, z, state, last); end
    $finish;
  end
endmodule
