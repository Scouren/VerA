//@ check: vpi
//@ run: task_as_function.c
//@ exit: 1
// IEEE 1364-2005 20.3: a system task registered by an application has no value; using
// it as a function is an error, and the design does not run.
module task_as_function;
  integer x;
  initial x = $random;
endmodule
