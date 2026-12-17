//@ args: --emit=lib -o nothing.a
// Declarations only: there is nothing to turn into machine code, and asking for a
// library says so instead of writing an empty one.
module empty(a, b);
  input a;
  output b;
endmodule
//~? ERROR VA0904
