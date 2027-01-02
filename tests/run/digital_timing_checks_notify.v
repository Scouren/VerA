//@ args: --run
// A timing check that is violated turns its notifier (IEEE 1364-2005 15.5), and the table of the cell makes an x of that. All cells hang on the same clock,
// data and reset, and each step violates one kind of check: the cells that have it show x, the others the value of the edge, and the step behind it clears all.
// What is expected stands in the calls of `step`, by hand from the table of the primitives.
`timescale 1ns/1ns
primitive ff(q, d, c, r, n); output q; reg q; input d, c, r, n;
  table ? ? 1 ? : ? : 0; 0 r 0 ? : ? : 0; 1 r 0 ? : ? : 1; ? n 0 ? : ? : -; * ? 0 ? : ? : -; ? ? n ? : ? : -; ? ? 0 * : ? : x; endtable
endprimitive
primitive ff2(q, d, c, r, n, m); output q; reg q; input d, c, r, n, m;
  table ? ? 1 ? ? : ? : 0; 0 r 0 ? ? : ? : 0; 1 r 0 ? ? : ? : 1; ? n 0 ? ? : ? : -; * ? 0 ? ? : ? : -; ? ? n ? ? : ? : -; ? ? 0 * ? : ? : x; ? ? 0 ? * : ? : x; endtable
endprimitive
primitive la(q, d, g, n); output q; reg q; input d, g, n;
  table 0 1 ? : ? : 0; 1 1 ? : ? : 1; ? n ? : ? : -; * 0 ? : ? : -; ? 0 * : ? : x; endtable  // (`? 0 ? : ? : -` would go by level, and before the notifier: 8.8)
endprimitive
module c_setup(output q, input d, c, r);    reg n; ff u(q, d, c, r, n); specify $setup(d, posedge c, 2, n); endspecify endmodule
module c_hold(output q, input d, c, r);     reg n; ff u(q, d, c, r, n); specify $hold(posedge c, d, 2, n); endspecify endmodule
module c_both(output q, input d, c, r);     reg n; ff u(q, d, c, r, n); specify $setuphold(posedge c, d, 2, 2, n); endspecify endmodule
module c_recovery(output q, input d, c, r); reg n; ff u(q, d, c, r, n); specify $recovery(negedge r, posedge c, 2, n); endspecify endmodule
module c_removal(output q, input d, c, r);  reg n; ff u(q, d, c, r, n); specify $removal(negedge r, posedge c, 2, n); endspecify endmodule
module c_width(output q, input d, c, r);    reg n; ff u(q, d, c, r, n); specify $width(posedge c, 3, 0, n); endspecify endmodule
module c_period(output q, input d, c, r);   reg n; ff u(q, d, c, r, n); specify $period(posedge c, 12, n); endspecify endmodule
module c_two(output q, input d, c, r);      reg n, m; ff2 u(q, d, c, r, n, m); specify $setup(d, posedge c, 2, n); $hold(posedge c, d, 2, m); endspecify endmodule
module c_silent(output q, input d, c, r);   reg n; ff u(q, d, c, r, n); specify $setuphold(posedge c, d, 2, 2); endspecify endmodule  // (nobody turns n)
module c_latch(output q, input d, g);       reg n; la u(q, d, g, n); specify $setuphold(negedge g, d, 2, 2, n); endspecify endmodule

module digital_timing_checks_notify;
  reg c, d, r; wire [9:0] q; integer good = 0, bad = 0;
  c_setup    u9(q[9], d, c, r);
  c_hold     u8(q[8], d, c, r);
  c_both     u7(q[7], d, c, r);
  c_recovery u6(q[6], d, c, r);
  c_removal  u5(q[5], d, c, r);
  c_width    u4(q[4], d, c, r);
  c_period   u3(q[3], d, c, r);
  c_two      u2(q[2], d, c, r);
  c_silent   u1(q[1], d, c, r);
  c_latch    u0(q[0], d, c);
  task look(input [8*12:1] what, input [9:0] want);
    begin
      $display("%s %b", what, q);
      if (q === want) good = good + 1; else begin bad = bad + 1; $display("   not %b", want); end
    end
  endtask
  // An edge with nothing violated: data 10 before it, high for 10.
  task clean(input v); begin #10 d = v; #10 c = 1; #10 c = 0; #5 look("clean", {10{v}}); end endtask
  initial begin
    c = 0; d = 0; r = 1; #20 r = 0; #20;
    //                                                                setup hold both recovery removal width period two silent latch
    c = 1; #1 d = 1; #9 c = 0; #5                    look("first, hold", 10'b0xx0000x01);  // the very first edge; (the latch is open, and follows)
    clean(1); clean(0);
    #19 d = 1; #1 c = 1; #10 c = 0; #5               look("setup",       10'bx1x1111x11);
    clean(1); clean(0);
    #10 c = 1; #1 d = 1; #9 c = 0; #5                look("hold",        10'b0xx0000x01);
    clean(0);
    #5 d = 1; r = 1; #14 r = 0; #1 c = 1; #10 c = 0; #5 look("recovery", 10'b111x111111);
    clean(1);
    #5 r = 1; #15 c = 1; #1 r = 0; #9 c = 0; #5      look("removal",     10'b0000x00001);  // (the reset still held at the edge; the latch has none)
    clean(1); clean(0);
    #10 d = 1; #10 c = 1; #1 c = 0; #14              look("width",       10'b11111x1111);
    clean(1); clean(0);
    #10 d = 1; #10 c = 1; #5 c = 0; #5 c = 1; #10 c = 0; #5 look("period", 10'b111111x111);
    clean(1); clean(0);
    #20 c = 1; #9 d = 1; #1 c = 0; #5                look("latch",       10'b000000000x);
    clean(0); clean(1);
    $display("%0d good %0d bad", good, bad);
    $finish;
  end
endmodule
