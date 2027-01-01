// Behavioural threads that wait for time, for edges and for conditions: 64 producers and consumers.
`ifndef N
`define N 100
`endif
module pair #(parameter K = 1)(input clk, output reg [15:0] total);
  reg [15:0] data; reg full; integer d;
  initial begin
    full = 0; data = K; d = 0;
    forever begin
      wait (!full); #(1 + K % 3) data = data * 5 + 1; full = 1;
      @(posedge clk) d = d + 1;
    end
  end
  initial begin
    total = 0;
    forever begin
      @(posedge full); #2; total = total ^ data;
      repeat (2) @(negedge clk);
      full = 0;
    end
  end
endmodule
module threads;
  reg clk; wire [16*64-1:0] t; genvar g;
  generate for (g = 0; g < 64; g = g + 1) begin : p pair #(g) u(clk, t[16*g +: 16]); end endgenerate
  initial begin clk = 0; repeat (2 * `N) #5 clk = ~clk; $display("%h", t[255:0]); $finish; end
endmodule
