//@ args: --emit=rtlil
// if/else in a combinational process is a switch with two arms, and the process ends
// in `sync always`. Both arms assign `y`, so its temporary needs no value from before
// the `if` and no latch is implied. `z` is the same multiplexer as a $mux cell (A is
// the value for select 0). `w` has a default assignment before a three-way choice.
// `v` is assigned with `<=`: in a combinational process that changes nothing but the
// moment the value lands (when the process ends), so it is the same case tree.
// cosim: a=1 : sel=1 : a=0 : b=1 : sel=0 : c=1 : b=0
module mux_if(sel, a, b, c, y, z, w, v);
  input sel, a, b, c;
  output y, z, w, v;
  reg y, w, v;
  wire z;
  always @(sel or a or b) begin
    if (sel)
      y = a;
    else
      y = b;
  end
  assign z = sel ? a : b;
  always @* begin
    w = c;
    if (sel)
      w = a;
    else if (b)
      w = ~c;
  end
  always @* begin
    v <= a;
    if (sel) v <= b;
  end
endmodule
