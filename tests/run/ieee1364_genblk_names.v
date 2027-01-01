//@ args: --run --std=1364-2005
// 12.4.3: a generated name that is taken gets leading zeros, wherever the other name is declared:
// before it, after it, as another block's label; the numbers count every construct.
module taken_before; parameter genblk2=0;
 generate genvar i; for(i=0;i<1;i=i+1) begin initial #1 $display("%m"); end endgenerate
 generate if(genblk2==0) begin initial #2 $display("%m"); end endgenerate
 generate case(1) 1: begin initial #3 $display("%m"); end endcase endgenerate endmodule
module taken_after; generate if(1) begin initial #4 $display("%m"); end endgenerate reg genblk1; endmodule
module taken_by_label;
 generate if(1) begin initial #5 $display("%m"); end endgenerate
 generate if(1) begin: genblk1 initial #6 $display("%m"); end endgenerate endmodule
module taken_twice; reg genblk1, genblk01; generate if(1) begin initial #7 $display("%m"); end endgenerate endmodule
