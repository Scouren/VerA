//@ check: vpi
//@ run: net_ports.c
// IEEE 1364-2005 26.6.6: the ports a net is behind (vpiPorts) and the ports of instances it is
// connected to (vpiPortInst); 26.6.1: where a module is defined; 27.29: delays put on an
// inter-module path delay the input port; 26.6.15: pulse limits by transition of a module path.
`timescale 1ns/1ns
module source(output y, input a);
  buf (y, a);
  specify (a => y) = (2, 3); endspecify
endmodule
module sink(input [1:0] v, input s);
endmodule
module net_ports;
  reg a;
  wire n;
  wire [1:0] w;
  source u1(n, a);
  sink u2({w[0], n}, n);
  sink u3(.s(n));
  initial begin
    a = 0;
    #50 a = 1;
    #40 $display("%b", u2.s);
  end
endmodule
