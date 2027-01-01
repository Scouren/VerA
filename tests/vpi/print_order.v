//@ check: vpi
//@ run: print_order.c
// The standard output in the order of the calls: $display, both kinds of descriptor, a VPI task.
module print_order;
  initial begin
    $display("1 $display");
    $say;
    $fdisplay(1, "2 $fdisplay(1)");
    $fdisplay(32'h8000_0001, "3 $fdisplay of STDOUT");
    $say;
    #1 $write("4 $write\n");
    $say;
    $display("5 $display");
  end
endmodule
