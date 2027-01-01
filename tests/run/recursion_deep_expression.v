//@ args: --run --std=1364-2005 -w
//@ exit: 3
// A recursion without an end (IEEE 1364-2005 10.4.1: an automatic function may call itself), each
// call 80 operators deep in an expression: an error, not the end of the stack.
module t;
  function automatic integer f(input integer n);
    f = n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(n+(f(n+1)))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))));
  endfunction
  function automatic integer g(input integer n);   // 15,000 plain calls are fine
    g = n == 0 ? 0 : 1 + g(n - 1);
  endfunction
  initial begin
    $display("%0d", g(15000));
    $display("%0d", f(0));
    $display("not reached");
  end
endmodule
