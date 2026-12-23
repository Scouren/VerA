//@ check: ui
//@ args: --run --std=1364-2005
//@ exit: 1
// IEEE 1364-2005: programs that were accepted without a word.
primitive two(o, a, b); output o; input a, b; table 0 ? : 0; 1 ? : 1; endtable endprimitive
module top;
  wire [3:0] v;
  wire [2:0] w;
  wire y1, y2;
  time t;
  and g1(y1, v, 1'b1);          //~ WARN VA0815
  two u1(y2, v, 1);             //~ WARN VA0815
  two u2[2:0](w, 1'b1, v);      //~ ERROR VA0813
  initial begin
    $display("%q", 1);          //~ ERROR VA0806
    $write("%d %y", 1, 2);      //~ ERROR VA0806
    $finish(7);                 //~ WARN VA0815
  end
endmodule
