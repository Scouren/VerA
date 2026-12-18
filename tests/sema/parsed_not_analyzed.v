//@ stage: sema
// The parser accepts the whole of IEEE 1364-2005 for Verilog and Verilog-AMS. What
// semantic analysis (the compiled path: HIR, AMIR, DMIR) has no meaning for yet is
// reported construct by construct as "not implemented", never dropped silently.
// (A Verilog-AMS design with digital processes is split instead, and its digital half
// checked by the digital elaborator: src/mixed, tests/mixed/.)
module m(clk, d, q);
  input clk;
  input [3:0] d;                      //~ ERROR VA0902
  output q;
  reg q;
  wire [3:0] w;                       //~ ERROR VA0902
  tri t;                              //~ ERROR VA0902
  integer i;                          //~ WARN VA0315
  parameter signed p = 1;             //~ ERROR VA0902
  time now;                           //~ ERROR VA0902
  and g (q, clk, clk);                //~ ERROR VA0902
  leaf #(3) u1 (clk);                 //~ ERROR VA0902
  leaf u2 (.a(clk));                  //~ ERROR VA0902
  assign w[0] = clk;                  //~ ERROR VA0902
  always @(posedge clk) begin : blk
    q <= d >> 1;                      //~ ERROR VA0902
    q <= &clk;                        //~ ERROR VA0902
    q <= {clk, clk};                  //~ ERROR VA0902
    case (clk) 0: q <= 1; endcase     //~ ERROR VA0902
    $display("x");                    // analysed (a system task is one statement kind for analog and digital code); tests/dmir/unimplemented.v pins what the digital lowering says
  end
  always @(clk or d[0]) q = clk;      //~ ERROR VA0902
  initial #5 q = 0;                   //~ ERROR VA0902
endmodule
module leaf(a);
  input a;
  parameter p = 0;
endmodule
