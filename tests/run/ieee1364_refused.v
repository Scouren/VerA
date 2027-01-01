//@ check: ui
//@ args: --run --std=1364-2005
//@ exit: 1
// IEEE 1364-2005: illegal programs that were accepted before the audit by clause.
module in_reg(a);
  input a;
  reg a;                                   //~ ERROR VA0808
endmodule
module port_expr({a, b}, c[n]);            //~ ERROR VA0312
                                           //~^ ERROR VA0401
  input a;
  input [3:0] c;
  integer n;
endmodule
module top;
  wire w, x, y;
  wire [1:0] z;
  reg q;
  in_reg i(w);
  port_expr p({w, x}, y);
  reg #5 d;                                //~ ERROR VA0814
  reg vectored [3:0] v;                    //~ ERROR VA0814
  initial begin : b
    reg l = 1;                             //~ ERROR VA0814
  end
  generate if (1) begin : g
    specparam s = 1;                       //~ ERROR VA0809
  end endgenerate
  function h(input h); h = 1; endfunction  //~ ERROR VA0301
  leaf s[0:1]();
  leaf s[2:3]();                           //~ ERROR VA0301
endmodule
module leaf; endmodule
