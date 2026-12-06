// --elab: $timeformat's suffix held in a variable; the digital lowering takes only a literal.
//! inherited IEEE 1364-2005 17.3.2
//! reject E1106
module t;
  reg [8*3:1] s;
  initial begin
    s = " ns";
    $timeformat(-9, 2, s, 10);
  end
endmodule
