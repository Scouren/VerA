//@ check: ui
//@ args: --stop-after=parse
// Error recovery: one mistake gives one error, and the next line is checked again.
module names;
  wire \ ;                               //~ ERROR VA0001
  reg a = ;                              //~ ERROR VA0202
  parameter p;                           //~ ERROR VA0201
  and g1;                                //~ ERROR VA0201
endmodule
module statements;
  reg a, b;
  integer i;
  initial begin
    @;                                   //~ ERROR VA0201
    wait a;                              //~ ERROR VA0201
    if a b = 1;                          //~ ERROR VA0201
    a = (1:2);                           //~ ERROR VA0201
    a[1:0:1] = 1;                        //~ ERROR VA0201
    for (i = 0; i < 3; i++) a = b;       //~ ERROR VA0201
    for (i = 0 i < 3; i = i + 1) a = b;  //~ ERROR VA0201
    assign a;                            //~ ERROR VA0201
    force a <= 1;                        //~ ERROR VA0201
    begin : 5 end                        //~ ERROR VA0201
    fork a = 1; end                      //~ ERROR VA0201
endmodule
module items;
  if (1) begin wire a; end else          // (the error is at the `endmodule`, which still ends the module)
endmodule                                //~ ERROR VA0204
module generated;
  begin : g wire w; end                  //~ WARN VA0208
  generate begin wire x; end endgenerate //~ WARN VA0208
endmodule
module last;
  wire a b;                              //~ ERROR VA0201
endmodule
