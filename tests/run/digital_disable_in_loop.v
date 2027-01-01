//@ args: --run
// `disable` of a block in a loop of a clocked process: the loop is not written out, or the block would end where it ended before.
module top; reg clk=0; reg [2:0] a=0; reg q=0; reg [4:0] c=20; integer n;
always @(posedge clk) begin : p integer i; begin : l for (i=0;i<1;i=i+1) begin q <= a[0]; if (c-22) disable l; q <= 1; end end end
initial for (n=0;n<6;n=n+1) begin a=n; c = 20+n; #1 clk=1; #1 clk=0; $display("%0d %b", n, q); end endmodule
