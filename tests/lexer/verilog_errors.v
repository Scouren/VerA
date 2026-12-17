//@ stage: parse
// A base that no digit of its own follows is reported where the number is used; a digit
// the base does not have ends the number, and what follows is a syntax error.
module m;
  reg [7:0] a;
  initial begin
    a = 8'h;            //~ ERROR VA0004
    a = 'b ;            //~ ERROR VA0004
    a = 4'b12;          //~ ERROR VA0201
    a = 1k;             //~ ERROR VA0207 scale factor
  end
endmodule
