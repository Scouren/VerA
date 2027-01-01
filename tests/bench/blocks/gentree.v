// parameterised trees: a recursive adder tree, a generate-for maximum tree on an unpacked wire array, a carry-select adder, a constant function
module addtree #(parameter N = 16, W = 12, O = 16) (input [N*W-1:0] d, output [O-1:0] s);
  generate if (N == 1) begin : leaf assign s = {{(O-W){1'b0}}, d}; end
    else begin : node wire [O-1:0] a, b; addtree #(.N(N/2), .W(W), .O(O)) l (.d(d[(N/2)*W-1:0]), .s(a)); addtree #(.N(N-N/2), .W(W), .O(O)) r (.d(d[N*W-1:(N/2)*W]), .s(b)); assign s = a + b; end endgenerate
endmodule
module maxtree #(parameter N = 16, W = 12) (input clk, input [N*W-1:0] d, output reg [W-1:0] m, output reg [3:0] idx);
  function integer log2(input integer v); integer t; begin t = v - 1; for (log2 = 0; t > 0; log2 = log2 + 1) t = t >> 1; end endfunction
  localparam L = log2(N); wire [W-1:0] v [0:2*N-2]; wire [3:0] ix [0:2*N-2]; genvar i;
  generate for (i = 0; i < N; i = i + 1) begin : in assign v[N-1+i] = d[i*W +: W]; assign ix[N-1+i] = i; end
    for (i = 0; i < N-1; i = i + 1) begin : t wire c = v[2*i+1] >= v[2*i+2]; assign v[i] = c ? v[2*i+1] : v[2*i+2]; assign ix[i] = c ? ix[2*i+1] : ix[2*i+2]; end endgenerate
  always @(posedge clk) begin m <= v[0]; idx <= ix[0]; end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [191:0] l; reg [31:0] sum; wire [15:0] s; reg [15:0] s1; wire [11:0] m; wire [3:0] ix; genvar g;
  generate for (g = 0; g < 6; g = g + 1) begin : w always @(posedge clk) if (rst) l[g*32 +: 32] <= 32'h1357 + g; else l[g*32 +: 32] <= l[g*32 +: 32] * 32'd1664525 + 32'd1013904223; end endgenerate
  addtree t (.d(l), .s(s)); maxtree x (.clk(clk), .d(l), .m(m), .idx(ix));
  always @(posedge clk) s1 <= s;
  reg v, v2; always @(posedge clk) if (rst) begin sum <= 0; v <= 0; v2 <= 0; end else begin v <= 1; v2 <= v; if (v2) sum <= {sum[30:0], sum[31]} ^ {s1, m, ix}; end
  assign q = sum;
endmodule
