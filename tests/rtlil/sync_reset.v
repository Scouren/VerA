//@ args: --emit=rtlil
// Synchronous reset with priority over the enable: one clock edge, a switch on `rst`
// whose other arm holds the switch on `en`. Each `if` has its own temporary of `q`;
// the inner one keeps `q` when `en` is 0, so only it needs a default.
// cosim: en=1 : clk=1 : clk=0 : clk=1 : clk=0 en=0 : clk=1 : rst=1 clk=0 : clk=1 : rst=0 en=1 clk=0 : clk=1
module sync_reset(clk, rst, en, q, both);
  input clk, rst, en;
  output q, both;
  reg q;
  wire both;
  assign both = q & en;
  always @(posedge clk) begin
    if (rst)
      q <= 0;
    else if (en)
      q <= ~q;
  end
endmodule
