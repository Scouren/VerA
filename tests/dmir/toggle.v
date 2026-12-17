//@ dump: dmir
// One CFG per process. Signals are memory (read / write), `<=` is a non-blocking write.
module toggle(clk, rst, en, q, both);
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
