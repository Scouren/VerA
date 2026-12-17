//@ dump: ast
module counter(clk, rst, d, q, any);
  input clk, rst, d;
  output q, any;
  reg q;
  wire any;
  assign any = d | q;
  always @(posedge clk or negedge rst)
    if (!rst) q <= 0;
    else q <= d;
  always @(d, q) begin
  end
  always @* begin
  end
  initial q = 0;
endmodule
