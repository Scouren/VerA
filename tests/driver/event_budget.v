//@ args: --run --event-budget=1000
//@ exit: 3
// A process that never lets time go on ends the run (IEEE 1364-2005 9.9.2, VA1202), after as many statements as the option says.
module t; reg a = 0; integer n = 0; always begin a = ~a; n = n + 1; end endmodule
