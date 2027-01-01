//@ check: cases
// IEEE 1364-2005: names, selects, force. Every expected value follows from the clause, not from a run.
`define C(n,g,w) $display("%s ok=%0d got=%0d want=%0d", n, (g)===(w), (g), (w));

//= escaped_hier ok --std=1364-2005
module \a.b (input x); reg \c[0] ; initial \c[0] =1; endmodule
module t; \a.b \u.1 (1'b0); integer \t ; initial begin #1 \t =4; `C("c",\u.1 .\c[0] ,1'b1) `C("t",t.t,4) end endmodule

//= scope_name_not_object ok --std=1364-2005
// 12.6 a): `t.v` looks for a *scope* named t; a variable t in between does not stop the search
module t; integer t; integer v; initial begin v=3; t=1; #1 `C("v",t.v,3) end endmodule

//= scope_name_not_object2 ok --std=1364-2005
module c; reg p; integer r; initial begin p=0; #1 r=p.k; `C("r",r,8) end endmodule
module p; integer k; initial k=8; c u(); endmodule

//= genblk_no_name_for reject VA0810 --std=1364-2005
module t; genvar i; for(i=0;i<1;i=i+1) begin localparam Q=1; end initial $display("ok=1 %d",genblk1[0].Q); endmodule

//= gate_hides_scope reject VA0810 --std=1364-2005
// 12.6 a): the search for `u` ends at the nearest instance of that name, also at a gate, which has nothing in it ...
module w; parameter v=23; endmodule
module t; w u(); if (1) begin : g wire o; and u(o,1'b1,1'b1); initial $display("ok=1 %d",u.v); end endmodule

//= gate_further_down ok --std=1364-2005
// ... but not at one that stands further down, nor at a net, which no name with a dot can mean.
module w; parameter v=23; endmodule
module t; w u(); w n(); if (1) begin : g wire o, n; initial $display("ok=%b", u.v == 23 && n.v == 23); and u(o,1'b1,1'b1); end endmodule

//= event_before_declared reject VA0814 --std=1364-2005
// 9.7.3: "An event name shall be declared explicitly before it is used", also to trigger it
module t; initial -> e; event e; endmodule

//= event_of_another_module ok --std=1364-2005
module t; reg a; m u(); initial begin a=0; #1 -> u.e; #1 `C("a",a,1) end always @(u.e) a=1; endmodule
module m; event e; endmodule

//= rej_real_index reject VA0802 --std=1364-2005
module t; reg [7:0] a; real r; initial a[r]=1; endmodule

//= rej_real_part reject VA0802 --std=1364-2005
module t; reg [7:0] a; real r; wire [1:0] w=a[r+:2]; endmodule

//= rej_real_bit reject VA0802 --std=1364-2005
module t; real r; wire w=r[0]; endmodule

//= force_release_bit ok --std=1364-2005
// 9.3.2: release of a constant bit-select: that bit follows its drivers again, the others stay forced
module t; wire [3:0] w; reg [3:0] d; assign w=d; initial begin d=0; force w=4'hf; #1 release w[3:2]; #1 `C("hi",w,4'b0011) release w[0]; #1 `C("b0",w,4'b0010) d=4'b1101; #1 `C("d",w,4'b1111) release w; #1 `C("all",w,4'b1101) force w[3:2]=2'b00; force w[1:0]=2'b10; #1 `C("two",w,4'b0010) release w[3:2]; #1 `C("one",w,4'b1110) end endmodule
