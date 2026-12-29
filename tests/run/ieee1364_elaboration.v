//@ args: --run --std=1364-2005
// Elaboration rules at their corners (IEEE 1364-2005 clauses 4, 9, 10, 12): each line says what it shows and what the standard gives.
module leaf; parameter p = 0; initial $display("%m %0d", p); endmodule

// 12.2.1: of several defparams of one parameter the last one in the source text counts, wherever it stands in the hierarchy.
module inner_first; defparam v.p = 2; leaf v(); endmodule
module text_order; inner_first a(); inner_last b(); defparam a.v.p = 1; defparam b.v.p = 1; endmodule   // a.v 1, b.v 2
module inner_last; defparam v.p = 2; leaf v(); endmodule
module loop_order; genvar i; for (i = 0; i < 2; i = i + 1) begin : g defparam u.p = i; leaf u(); end defparam g[1].u.p = 7; endmodule   // 0, 7

// 12.8.1 b: a defparam changes an instance that was elaborated before the hierarchy reached it, and what is generated from its parameter.
module reaches_back; defparam late.a.p = 3; defparam late.w.n = 2; defparam late.s.u = 8'hff; endmodule
module late; leaf a(); wide w(); sized s(); reaches_back r(); endmodule   // 3, two blocks, 255 (unsigned as the value is)
module wide; parameter n = 1; genvar i; for (i = 0; i < n; i = i + 1) begin : g initial $display("%m"); end endmodule
module sized; parameter u = 0; initial $display("%m %0d", u); endmodule

// 9.5, 12.4.2: the expressions of a generate-case and of a case statement in a constant function share their size, their sign and their kind.
module cases;
  parameter signed [3:0] P = -1;
  case (P) -1: initial #1 $display("signed"); default: initial #1 $display("wrong"); endcase
  case (P) 32'd15: initial #2 $display("unsigned"); default: initial #2 $display("wrong"); endcase
  case (3'sb111) 2'sb11: initial #3 $display("sign-extended"); default: initial #3 $display("wrong"); endcase
  case (32'h8000_0000) 2147483648.0: initial #4 $display("real"); default: initial #4 $display("wrong"); endcase
  function integer f(input integer x); case (x) -1.0: f = 1; default: f = 2; endcase endfunction
  function integer g(input integer x); casez (x[3:0]) 4'b1??0: g = 1; 4'b0?1?: g = 2; default: g = 3; endcase endfunction
  localparam A = f(-1), B = g(8), C = g(3), D = g(5);
  initial #5 $display("%0d %0d %0d %0d, %0d %0d %0d %0d", A, B, C, D, f(-1), g(8), g(3), g(5));   // 1 1 2 3 both times
endmodule

// 10.4.5, 12.7: a constant function written after its use is found in its own module or block before one of the modules above.
module nearest; localparam W = f(4); function integer f(input integer n); f = n * 10; endfunction
  if (1) begin : g
    localparam V = h(2);
    function integer h(input integer n); h = n + 1; endfunction
    initial #6 $display("%0d %0d %0d", W, V, f(1));   // 40 3 10
  end
endmodule
module above; nearest n(); function integer f(input integer n); f = 1000; endfunction function integer h(input integer n); h = 2000; endfunction endmodule

// 4.5: a net is implied by its use although a module above has an instance of that name, or is called so.
module implied(input a, output y); assign sum = a; not (names, sum); assign y = names; endmodule
module names; reg a = 0; wire y; leaf sum(); implied i(a, y); initial #7 $display("%b", y); endmodule   // 1

// 12.4: a module that instantiates itself until a condition ends it.
module chain #(parameter N = 1) (input a, output y);
  if (N == 0) assign y = a; else begin : g wire t; not (t, a); chain #(N - 1) c(t, y); end
endmodule
module deep; reg a = 0; wire y; chain #(301) c(a, y); initial #8 $display("%b", y); endmodule   // 1
