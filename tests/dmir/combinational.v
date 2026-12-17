//@ dump: dmir
module mux(sel, a, b, y, z);
  input sel, a, b;
  output y, z;
  reg y;
  wire z;
  assign z = sel ? a : b;
  always @* begin
    y = b;
    if (sel == 1) y = a;
  end
endmodule
// CHECK: module mux signals(sel:wire, a:wire, b:wire, y:reg, z:wire)
// CHECK: process 0: assign
// CHECK: = select %[[#]], %[[#]], %[[#]]
// CHECK-NEXT: write z
// CHECK: process 1: always @(*)
// CHECK: write y
// CHECK: condbr
// CHECK: write y
