//@ dump: hir
//@ args: -x verilog-ams
module flop(clk, rst, d, q, busy);
  input clk, rst, d;
  output q, busy;
  reg q;
  assign busy = d ^ q;
  always @(posedge clk or negedge rst)
    if (!rst) q <= 0;
    else q <= d;
endmodule
// CHECK: net clk: wire input
// CHECK: net q: reg output
// CHECK: assign
// CHECK-NEXT: drive busy = bitxor(signal(d), signal(q))
// CHECK: always @(posedge clk, negedge rst)
// CHECK-NEXT: if not(signal(rst))
// CHECK-NEXT: drive q <= 0
// CHECK-NEXT: else
// CHECK-NEXT: drive q <= signal(d)
