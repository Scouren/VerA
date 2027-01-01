//@ check: ui
//@ args: --run --std=1364-2005
//@ exit: 1
// IEEE 1364-2005 10.4.4: no procedural continuous assignment in a function.
module top;
  wire w;
  reg q;
  function f(input a);
    begin
      assign q = 1;     //~ ERROR VA0809
      deassign q;       //~ ERROR VA0809
      force w = 1;      //~ ERROR VA0809
      release w;        //~ ERROR VA0809
      f = a;
    end
  endfunction
  initial $display("%b", f(1'b1));
endmodule
