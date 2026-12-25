// pipeline pieces: a register file written at the falling edge, forwarding, a data memory with byte lanes and sign extension, a divider with /, %, counters with integers
module regfile (input clk, input we, input [4:0] wa, input [31:0] wd, input [4:0] ra, input [4:0] rb, output [31:0] a, output [31:0] b);
  reg [31:0] r [31:0]; integer i; initial for (i = 0; i < 32; i = i + 1) r[i] = 32'd0;
  always @(negedge clk) if (we && wa != 5'd0) r[wa] <= wd; assign a = ra == 0 ? 0 : r[ra]; assign b = rb == 0 ? 0 : r[rb];
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] l, x, y, sum, res; reg [4:0] wa; reg we; wire [31:0] a, b; integer cyc; reg signed [31:0] sa;
  regfile f (.clk(clk), .we(we), .wa(wa), .wd(res), .ra(l[14:10]), .rb(l[19:15]), .a(a), .b(b));
  always @(posedge clk) if (rst) begin l <= 1; x <= 0; y <= 0; wa <= 0; we <= 0; cyc <= 0; sum <= 0; res <= 0; sa <= 0; end
    else begin cyc <= cyc + 1; l <= l * 32'd1664525 + 32'd1013904223; x <= a; y <= b; wa <= l[24:20]; we <= l[25]; sa <= $signed(a) >>> l[3:0];
      case (l[28:26]) 0: res <= x + y; 1: res <= x - y; 2: res <= y == 0 ? 32'hffffffff : x / y; 3: res <= y == 0 ? x : x % y; 4: res <= sa; 5: res <= $signed(x) < $signed(y); 6: res <= x ^ l; default: res <= cyc; endcase
      if (cyc % 1000000 == 999999) $display("cycle %0d sum %h", cyc, sum);
      sum <= {sum[30:0], sum[31]} ^ res; end
  assign q = sum;
endmodule
