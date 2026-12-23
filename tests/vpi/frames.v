//@ check: vpi
//@ run: frames.c
// Activations of automatic tasks and functions (IEEE 1364-2005 26.6.20): vpiFrame, its relations,
// and the automatic variables of one activation. Expected values: from the program by hand.
module top;
  integer res;
  task automatic fact(input integer n, output integer r);
    integer below;
    begin
      below = -n;
      if (n <= 1) begin
        $deepest;
        r = 1;
      end else begin
        fact(n - 1, below);
        r = n * below;
      end
    end
  endtask
  function automatic integer sum(input integer n);
    sum = n == 0 ? $nested : n + sum(n - 1);
  endfunction
  task automatic pause(input integer id, input integer d);
    integer left;
    begin
      left = 100 * id;
      #d left = left + 1;
      if (id == 2) $last;
    end
  endtask
  task plain;
    $static;
  endtask
  task automatic outer(input integer n);
    plain;
  endtask
  initial begin
    fact(3, res);
    if (res !== 10) $display("FAIL res = %0d", res);       // the application makes the outer n 5: 5 * 2 * 1
    res = sum(4);
    if (res !== 1010) $display("FAIL sum = %0d", res);     // 4 + 3 + 2 + 1 + 1000
    outer(1);
    fork
      pause(1, 5);
      pause(2, 7);
      #3 $between;
    join
    $after;
  end
endmodule
