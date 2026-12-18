//@ check: vpi
//@ run: reset.c
// vpi_control(vpiReset) (Verilog-AMS 12.36, IEEE 1364-2005 C.7): the run ends and the
// design starts again at time 0, its variables x again (no value change), its processes
// from their first statement; callbacks on objects stay; the simulation's start and end
// actions happen once.
module reset;
  reg [3:0] r;
  initial begin
    r = 1;
    #2 r = 2;
    #4 r = 3;
    #4 $finish;
  end
endmodule
