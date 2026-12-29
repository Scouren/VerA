//@ args: --emit=rtlil
// cosim: clean
// An input of type tri0 or tri1 that is left open has the value of its pull (IEEE 1364-2005 4.6.5).
module leaf(input tri1 [1:0] a, input tri0 b, input c, output [2:0] y);
  assign y = {a, b} ^ {3{c}};
endmodule

module pulled_inputs(input c, d, output [2:0] y0, y1);
  leaf open(.a(), .c(c), .y(y0));
  leaf driven({c, d}, d, c, y1);
endmodule
