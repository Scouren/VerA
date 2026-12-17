//@ check: run
//@ run: en=1 : clk=1 : clk=0 : clk=1 : clk=0 en=0 : clk=1 : rst=1 clk=0 : clk=1 : rst=0 en=1 clk=0 : clk=1
// A clocked process and a continuous assignment, compiled the Verilator way: the
// executable sets the inputs of each step, calls the generated eval once and prints
// every signal. q toggles on a rising clk while en is 1, holds while en is 0, and is
// cleared by rst; `both` follows q & en in the same step.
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
