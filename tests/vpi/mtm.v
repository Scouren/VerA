//@ check: vpi
//@ run: mtm.c
// vpi_get_delays and vpi_put_delays with mtm_flag (IEEE 1364-2005 27.8, 27.29, Tables 27-1 and
// 27-2): the minimum and maximum written in min:typ:max, or put by an application, beside the typical value.
`timescale 1ns/1ns
module cell_(a, clk, d, y);
  input a, clk, d;
  output y;
  specparam lo = 2, hi = 9;
  buf (y, a);
  specify
    (a => y) = (1:3:5, lo:4:hi);
    $setuphold(posedge clk, d, (2:3:4), 1);
  endspecify
endmodule
module top;
  reg a, clk, d;
  wire y, z, w;
  integer n;
  bufif1 #(1:2:3, 4:5:6, 7) g(z, a, 1'b1);
  wire #(2:4:6) v = a;
  cell_ u(a, clk, d, y);
  initial begin
    clk = 0; d = 0; a = 0;
    #100 $look;
    a = 1;
    #10 if (z !== 0) $display("FAIL z early");   // 11 put
    #2 if (z !== 1) $display("FAIL z late");
  end
endmodule
