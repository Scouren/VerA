//@ args: --run
// Registers with `<= #1` and without on one clock, in equal instances, and somebody who waits for one of them by its path. The kernels leave in the middle of
// such a step, and what the processes write then takes its place in the queue, all of it and once, also where the queue has just no room for it.
primitive dff_p(q, d, c, clr_); output q; reg q; input d, c, clr_;
  table 0 r ? : ? : 0; 1 r 1 : ? : 1; ? ? 0 : ? : 0; * b 1 : ? : -; ? f 1 : ? : -; ? b p : ? : -; endtable
endprimitive
module cell_(output Q, input D, input CK, input RN);
  reg NOTIFIER; wire n; dff_p #1 u(n, D, CK, RN); buf (Q, n);
endmodule
module part(input clk, input rn, input [7:0] b, output [4:0] q);
  reg x, y, z, r2, r1; wire alias, nc1, nc2;
  always @(posedge clk or negedge r2) if (!r2) x <= 0; else x <= b[3];
  cell_ u(q[2], nc1, clk, r2), v(q[1], nc2, clk, rn);    // the event queue has these, and the registers that they go by
  always @(posedge alias) y <= b[3];
  assign alias = clk;
  always @(posedge clk) {r2, r1} <= {r1, 1'b1};
  always @(posedge clk) z <= #1 b[4];
  assign q[4:3] = {z, y}; assign q[0] = x;
endmodule
module digital_leave_full_queue;
  reg clk; reg [7:0] b = 8'hc4; wire rn; wire [4:0] q0, q1, q2, q3;
  part u0(clk, rn, b, q0), u1(clk, rn, b, q1), u2(clk, rn, b, q2), u3(clk, rn, b, q3);
  initial begin #1 clk = 0; #4 forever begin clk = 1; #5 clk = 0; #5; end end
  always @(negedge clk) b <= b * 5 + 3;
  always @(posedge clk) #4 $display("%0t %b %b %b %b", $time, q0, q1, q2, q3);
  initial @(posedge u1.x);
  initial #100 $finish;
endmodule
