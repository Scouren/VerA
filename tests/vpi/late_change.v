//@ check: vpi
//@ run: late_change.c
// A value change in one body asks for the statements of another (cbStmt) while that one runs: it is told
// of the next one on.
module late_change;
  integer i, sum;
  initial begin
    sum = 0;
    for (i = 0; i < 4; i = i + 1) begin
      sum = sum + i;
      sum = sum + 1;
    end
    $display("%0d", sum);
  end
endmodule
