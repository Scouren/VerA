//@ stage: parse
// One mistake, one diagnostic, and the parser carries on: every construct below is
// broken in one place.
module m (input a, output b, c;       //~ ERROR VA0201
  wire [7:0 w;                        //~ ERROR VA0201
  reg r = ;                           //~ ERROR VA0202
  assign = a;                         //~ ERROR VA0201
  and (b, a,, );                      // blank terminals parse; arity is checked later
  leaf #(.P(1) u1 (a);                //~ ERROR VA0201
  initial begin
    case (a) 1 r = 0; endcase         //~ ERROR VA0201
    for (r = 0; r < 1) r = 1;         //~ ERROR VA0201
    r = {};                           //~ ERROR VA0202
    r = a ? b;                        //~ ERROR VA0201
    (* attr r = 1;                    //~ ERROR VA0201
    fork r = 1; end                   //~ ERROR VA0201
  end                                 //~ ERROR VA0204
  function f; input x; f = x;
endmodule                             //~ ERROR VA0201 expected `endfunction`
module n;
  specify
    (a => b) 3;                       //~ ERROR VA0201
    bogus;                            //~ ERROR VA0201
  endspecify
endmodule
primitive p (o, i);
  output o; input i;
endprimitive                          //~ ERROR VA0201 expected `table`
