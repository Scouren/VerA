//@ check: vpi
//@ run: late_events.c
// Callbacks that are placed late: values read at the end of compilation, before anything ran, and then
// watched; statements asked for (cbStmt) in the middle of a body, by its own task, by a function in
// one of its expressions, and by a value change that another process makes.
module late_events;
  reg [7:0] last, first;
  reg [7:0] n;
  reg go;
  always @(posedge go) begin
    n = n + 8'd1;
    n = n + 8'd2;
  end
  initial begin
    first = 1;
    $look(0);
    first = 2;
    last = first + $seen(8'd3);
    first = 3;
    go = 0;
    n = 10;
    repeat (2) begin
      #5 go = 1;
      last = last + 1;
      #5 go = 0;
    end
    $display("%0d %0d %0d", first, last, n);
    $finish(0);
  end
endmodule
