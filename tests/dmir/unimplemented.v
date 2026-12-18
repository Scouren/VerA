//@ stage: lower
module m(clk, q);
  input clk;
  output q;
  reg q;
  parameter integer init = 1;
  integer count;                      //~ WARN VA0315
  always @(posedge clk) begin
    q <= init;                        //~ ERROR VA0902
    count = 2;                        //~ ERROR VA0902
    $display("q=%b", q);              //~ ERROR VA0902
  end
endmodule
