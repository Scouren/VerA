// --run: IEEE 1364-2005 §15.3.6 lets a $nochange end edge offset be
// negative (a window ending before its trailing reference edge); VerA's
// digital engine does not evaluate one.
//! inherited IEEE 1364-2005 15.3.6
//! reject E1149
module t;
  reg clk, d;
  specify
    $nochange(posedge clk, d, 0, -1);
  endspecify
  initial begin clk = 0; d = 0; #5 clk = 1; #5 $finish; end
endmodule
