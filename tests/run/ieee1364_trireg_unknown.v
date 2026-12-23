//@ args: --run --std=1364-2005 -w
// A trireg net behind a switch with an unknown control (IEEE 1364-2005 4.6.3, 7.10, 7.13): the net has the
// driver's value or keeps its charge, so %v shows both; a charge of the driver's own value adds nothing.
module top;
  reg d, c;
  wire dd = d;
  trireg (medium) t;
  trireg (large) u;
  nmos (t, d, c);
  tranif1 (u, dd, c);
  initial begin
    d = 0; c = 1;
    #1 $display("%v %v", t, u);   // St0 St0
    c = 0;
    #1 $display("%v %v", t, u);   // Me0 La0: the charge
    d = 1; c = 1'bx;
    #1 $display("%v %v %b", t, u, {t, u});   // 0 as charge or 1 from the driver
    d = 1; c = 1;
    #1 $display("%v %v", t, u);   // St1 St1
    c = 1'bx;
    #1 $display("%v %v %b", t, u, {t, u});   // 1 or high impedance: StH
    d = 0;
    #1 $display("%v %v %b", t, u, {t, u});   // 0 from the driver, or the charge
    c = 0;
    #1 $display("%v %v", t, u);   // the charge of an unknown value
  end
endmodule
