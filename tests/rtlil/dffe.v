//@ args: --emit=rtlil
// A flip-flop with an enable, and a continuous assignment. The `always` becomes one
// process: `q` keeps its value (assign $0\q \q) unless `en` selects `d`, and the edge
// rule updates `q` from that temporary. The `assign` becomes a cell and a `connect`.
// cosim: en=1 d=1 : clk=1 : clk=0 d=0 : clk=1 : clk=0 en=0 d=1 : clk=1
module dffe(clk, en, d, q, y);
  input clk, en, d;
  output q, y;
  reg q;
  wire y;
  always @(posedge clk) if (en) q <= d;
  assign y = q & en;
endmodule
