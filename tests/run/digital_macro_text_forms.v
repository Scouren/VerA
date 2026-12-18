//@ check: golden
//@ args: -x verilog --std=1364-2005 --run
// IEEE 1800-2017 22.5.1 macro text forms, read under every standard; under
// --std=1364-* they draw warning VA1101.
`define msg(x,y) `"x: `\`"y`\`"`"
`define append(f) f``_master
`define wrap(a) `"[a]`"
module macro_text_forms;
  integer clock_master;
  initial begin
    clock_master = 5;
    $display(`msg(left side,right side));
    $display("%0d", `append(clock));
    $display(`wrap( spaced   out ));
  end
endmodule
