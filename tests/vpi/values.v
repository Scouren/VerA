//@ check: vpi
//@ run: values.c
// vpi_get_value and vpi_put_value (IEEE 1364-2005 27.14, 27.32): every format, delays,
// scheduled events and their cancellation, nets, named events, refusals.
`timescale 1ns/1ns
module values;
  parameter P = 3;
  reg [34:0] wide;
  reg [3:0] nib;
  reg [11:0] known;
  reg [39:0] text;
  real rv;
  integer k;
  time tv;
  reg a, b;
  reg [1:0] c;
  reg [7:0] d;
  wire [7:0] wn;
  reg [7:0] mem [0:3];
  event ev;
  integer hits;
  assign wn = d;
  always @ev hits = hits + 1;
  initial begin
    known = 12'ha71;
    text = "VerA!";
    k = -7;
    tv = 64'd5000000000;
    d = 8'h01;
    hits = 0;
    mem[2] = 8'h5a;
    #8 d = 8'h02;
    #2 $display("t=%0t a=%0d b=%0d c=%0d hits=%0d wn=%h", $time, a, b, c, hits, wn);
  end
endmodule
