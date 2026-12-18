//@ check: vpi
//@ run: model.c
// The object model added by branch vpi2: UDP definitions and table entries (26.6.14),
// generate scope arrays (26.6.44), parameter assignments (26.6.12), ports before nets in
// vpi_handle_by_name, active force/assign statements as drivers and loads (26.6.6,
// 26.6.23), vpiIndex iteration (26.6.11), cbNextSimTime, the current time queue.
`timescale 1ns/1ns
primitive mlatch (q, d, en);
  output q;
  reg q;
  input d, en;
  initial q = 1;
  table
     1  1 : ? : 1;
     0 (01) : ? : 0;
     ?  0 : ? : -;
  endtable
endprimitive

module leaf #(parameter W = 2) ((* pattr = W *) input [W-1:0] a, output y);
  assign y = a[0];
endmodule

(* top_attr = 2 *) module model;
  (* flag, level = 5, level = 6 *) reg d;
  reg en, a, r;
  wire q, y, s;
  wire [1:0] bus;
  event ev [0:1][2:3];
  integer kk, hits;
  initial begin kk = 0; hits = 0; end
  always @(ev[0][3]) hits = hits + 1;
  initial begin : refs
    #10 -> ev[1][3];
    -> ev[kk][3];
  end
  mlatch l (q, d, en);
  leaf #(.W(2)) u ((* cattr = 4 *) .a(bus), .y(s));
  leaf #(4) v (4'b0, );
  genvar g;
  generate for (g = 0; g < 3; g = g + 1) begin : gen
    wire w;
    leaf #(1) inner (1'b1, w);
  end endgenerate
  initial begin
    d = 1; en = 1; a = 1; r = 0;
    #1 force y = a;
    #1 release y;
    #1 assign r = a;
    #1 deassign r;
    #1 $finish(0);
  end
endmodule
