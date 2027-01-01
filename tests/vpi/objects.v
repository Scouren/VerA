//@ check: vpi
//@ run: objects.c
// The object model (IEEE 1364-2005 26.6): modules and arrays of them, nets, regs,
// variables and their arrays, parameters, ports, primitives, continuous assignments,
// processes, tasks and functions; names, types, properties, relations, refusals.
`timescale 1ns/1ps
module objects;
  parameter P = 4;
  localparam L = P * 2;
  wire [7:0] bus;
  wire s;
  reg [3:0] r;
  reg [7:0] mem [0:3];
  reg [1:0] grid [0:1][2:3];
  integer ints [1:2];
  real reals [0:1];
  wire [1:0] nets [0:2];
  event ev;
  integer i;
  time t;
  assign bus = {4'b0, r};
  and g1 (s, r[0], r[1]);
  leaf u (.a(bus), .y());
  leaf #(.W(4)) arr [1:0] (.a(r), .y());
  initial begin : blk
    reg inner;
    r = 4'd9;
    mem[1] = 8'h11;
    ints[2] = 42;
    grid[1][3] = 2'b10;
  end
  always @(r) i = r;
  task tk;
    input x;
    begin end
  endtask
  function [3:0] fn;
    input [3:0] v;
    fn = v;
  endfunction
endmodule
module leaf (a, y);
  parameter W = 8;
  input [W-1:0] a;
  output y;
  wire inner;
  assign y = a[0];
endmodule
