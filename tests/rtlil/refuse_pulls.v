//@ args: --emit=rtlil
//@ exit: 1
// A pull inside an instance acts when the net outside is let go: RTLIL cannot say that.
module leaf(input tri1 a, output y);
  assign y = a;
endmodule

module pad(inout tri1 p, output y);
  assign y = p;
endmodule

module refuse_pulls(input d, e, inout p, output [3:0] y);
  wire t, open;
  bufif1 (t, d, e);
  leaf a(t, y[0]);
  leaf b(open, y[1]);
  leaf c(e ? d : 1'bz, y[2]);
  pad u(p, y[3]);
endmodule
