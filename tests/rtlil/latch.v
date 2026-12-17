//@ args: --emit=rtlil
// An `if` without `else` in a combinational process: when `en` is 0 nothing assigns
// `q`, so its temporary takes the value from before the `if`, which is `q` itself.
// That feedback under `sync always` is a level-sensitive latch (Yosys: proc_dlatch).
// cosim: d=1 : en=1 : d=0 : d=1 : en=0 : d=0 : en=1
module latch(en, d, q, qn);
  input en, d;
  output q, qn;
  reg q;
  wire qn;
  always @(en or d)
    if (en) q = d;
  assign qn = ~q;
endmodule
