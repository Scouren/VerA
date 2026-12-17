//@ check: run
//@ run: rst_n=1 : clk=1 : clk=0 : clk=1 : clk=0 : clk=1 : clk=0 : clk=1 : rst_n=0 : rst_n=1 clk=0 : clk=1
// A register that is itself a clock: `half` toggles on clk and clocks `quarter`. The
// second process must run in the same eval in which `half` rises, which is why eval
// repeats its schedule while a clocked process ran. `quarter` also has an asynchronous
// active-low reset (two events in one sensitivity list), and `slow` falls on negedge.
module divider(clk, rst_n, half, quarter, slow);
  input clk, rst_n;
  output half, quarter, slow;
  reg half, quarter, slow;
  always @(posedge clk) half <= ~half;
  always @(posedge half or negedge rst_n) begin
    if (!rst_n)
      quarter <= 0;
    else
      quarter <= ~quarter;
  end
  always @(negedge clk) slow <= half;
endmodule
