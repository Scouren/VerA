//@ check: cases
// IEEE 1364-2005: rules that the suites of other compilers asked for and ours had not. Every expected value follows from the clause, not from a run.
`define C(n, g, w) $display("%s ok=%0d got=%0h want=%0h", n, (g) === (w), (g), (w));

//= logic_array_of_scalars ok
// 17.5.1, the clause's own example: the output terms are a concatenation of variables
module t;
  reg a1, a2;
  reg b1, b2;
  reg [1 : 2] mem[1 : 2];
  initial begin
    mem[1] = 2'b10;
    mem[2] = 2'b11;
    a1 = 1;
    a2 = 0;
    $async$and$array(mem, {a1, a2}, {b1, b2});
    #1 `C("b", {b1, b2}, 2'b10) a2 = 1;
    #1 `C("b", {b1, b2}, 2'b11)
  end
endmodule

//= literal_with_nul_characters ok
// 5.2.3: a string is the vector of its characters, a NUL one of them
module t;
  reg [8 * 24 - 1 : 0] s;
  initial begin
    $sformat(s, "%x:%0x:%s", "\000a\000b", "\000a\000b", "\000a\000b");
    `C("s", s, "00610062:610062: a b")
  end
endmodule

//= zero_replication_is_evaluated ok
// 5.1.14: the operand of a replication is evaluated exactly once, also where its constant is zero
module t;
  integer seed, was;
  reg [7 : 0] w;
  initial begin
    seed = 1;
    was = seed;
    w = {{0{$random(seed)}}, 8'd5};
    `C("w", w, 8'd5) `C("ran", seed != was, 1'b1)
  end
endmodule

//= specparam_further_down ok
// 4.10.3: only outside a specify block a specparam is declared before it is referenced
module t;
  specify
    specparam value = 2 * delay;
    specparam delay = 21;
  endspecify
  initial
    `C("value", value, 42)
endmodule

//= keywords_with_comments ok
// 19.11, 3.3: comments and line ends stand between any two tokens
`begin_keywords /* a */  // b
/* c */ "1364-2001" module t;
  reg uwire;
  initial begin
    uwire = 1;
    `C("uwire", uwire, 1'b1)
  end
endmodule
`end_keywords

//= itor_of_a_real ok
// 17.8, 4.8.2: the argument is an integer: a real is rounded to one
module t;
  real r;
  initial begin
    r = 10.5;
    `C("up", $rtoi($itor(r)), 11) `C("down", $rtoi($itor(-1.4) * 10), -10)
  end
endmodule

//= gate_instance_further_down ok
// 4.11: until the instance is declared, its name is that of a scope around
module t;
  parameter g1 = 23;
  generate
    if (1) begin : b
      wire o;
      initial
        #1 `C("g1", g1, 23) and g1(o,
                                     1'b1,
                                     1'b1);
    end
  endgenerate
endmodule

//= switches_that_turn_each_other ok
// 7.6, 11.6.4: a pass gate whose control is a net of the same switches, all of them unknown at first
module buffer
    (input a,
     inout y);
  supply1 vdd;
  supply0 vss;
  wire w;
  tranif0(w, vdd, a);
  tranif1(w, vss, a);
  tranif0(y, vdd, w);
  tranif1(y, vss, w);
endmodule
module t;
  reg a;
  wire y;
  buffer u(a,
           y);
  initial begin
    #1 `C("x", y, 1'bx) a = 0;
    #1 `C("0", y, 1'b0) a = 1;
    #1 `C("1", y, 1'b1) a = 0;
    #1 `C("0", y, 1'b0)
  end
endmodule

//= forced_net_beside_a_tran ok
// 9.3.2, 7.6: the force stands for the drivers of its net, so the net behind the switch has two that disagree
module t;
  reg a;
  wire x, y;
  assign (weak1, weak0) x = a;
  assign y = a;
  tran(x, y);
  initial begin
    a = 1;
    #1 `C("y", y, 1'b1) force x = 1'b0;
    #1 `C("x", x, 1'b0) `C("y", y, 1'bx) a = 0;
    #1 `C("y", y, 1'b0) release x;
    a = 1;
    #1 `C("x", x, 1'b1) `C("y", y, 1'b1)
  end
endmodule

//= forced_net_and_an_inout_port ok
// 9.3.2, 12.3.8: port and net are one net, forced as one, whether all of the net or a part of it is connected
module d
    (input en,
     input [1 : 0] v,
     inout [1 : 0] b);
  assign b = en ? v : 2'bz;
endmodule
module t;
  reg en;
  reg [1 : 0] v;
  wire [1 : 0] w;
  wire [3 : 0] p;
  d a(en,
      v,
      w);
  d c(en,
      v,
      p[2 : 1]);
  initial begin
    en = 1;
    v = 2'b10;
    force w = 2'b01;
    force p = 4'b0011;
    #1 `C("whole", a.b, 2'b01) `C("part", c.b, 2'b01) release w;
    release p;
    #1 `C("whole", a.b, 2'b10) `C("part", c.b, 2'b10) force c.b = 2'b01;
    #1 `C("net", p, 4'bz01z)
  end
endmodule

//= parameter_named_without_a_value ok
// 12.2.2.2: `.P()` leaves the default, so the parameter is not assigned twice
module m
    #(parameter P = 1);
endmodule
module t;
  m #(.P(),
      .P(2))
  u();
  m #(.P(3),
      .P())
  v();
  m #(.P(),
      .P())
  w();
  initial begin
    `C("u", u.P, 2) `C("v", v.P, 3) `C("w", w.P, 1)
  end
endmodule

//= rej_gate_instance_as_a_value reject VA0311
module t;
  integer g1;
  generate
    if (1) begin : b
      wire o;
      and g1(o,
             1'b1,
             1'b1);
      initial
        $display(g1);
    end
  endgenerate
endmodule

//= rej_udp_instance_as_a_value reject VA0311
primitive inv
    (o, i);
  output o;
  input i;
  table
    0 : 1;
    1 : 0;
  endtable
endprimitive
module t;
  integer u;
  generate
    if (1) begin : b
      wire o;
      inv u(o,
            1'b1);
      initial
        $display(u);
    end
  endgenerate
endmodule

//= rej_array_of_one_gate_with_two_bits reject VA0813
// 7.1.6: one bit per instance, also where there is one
module t;
  reg [1 : 0] in;
  wire o;
  buf b[0 : 0](o, in[1 : 0]);
endmodule

//= rej_hierarchical_call_in_a_constant_function reject VA0806
// 10.4.5
module t;
  function integer f
      (input integer i);
    f = i + 1;
  endfunction
endmodule
module top;
  t t();
  function integer g
      (input integer i);
    g = t.f(i);
  endfunction
  localparam p = g(1);
endmodule

//= rej_value_of_an_input_port reject VA0208 -Werror=lrm
// A.2.1.2: only an `output` variable has one
module t
    (input [31 : 0] x = 1);
endmodule

//= rej_bare_generate_block reject VA0208 -Werror=lrm
// A.4.2, 12.4
module t;
  generate
    begin : a
      reg b;
    end
  endgenerate
endmodule

//= rej_input_port_driven_inside reject VA0815 -Werror=digital
// 12.3.8: the port is not turned into an inout, so there is a warning
module m
    (input a);
  assign a = 1'b0;
endmodule
module t;
  wire w;
  m u(w);
  initial
    #1 `C("w", w, 1'bz)
endmodule

//= input_port_with_a_pull ok -Werror=digital
// 7.8: what an open input is
module m
    (input a,
     output b);
  pullup(a);
  assign b = a;
endmodule
module t;
  wire w, x;
  m u(w,
      x);
  initial
    #1 `C("x", x, 1'b1)
endmodule
