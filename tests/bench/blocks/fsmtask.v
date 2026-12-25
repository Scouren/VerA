// a state machine whose states call tasks that write the module's registers, two-process style with next-state logic, a named block left by disable
module fsm (input clk, input rst_n, input [7:0] in, input vld, output reg [15:0] crc, output reg [7:0] len, output reg ok, output reg [3:0] first);
  localparam [2:0] IDLE = 0, HDR = 1, LEN = 2, PAY = 3, CHK = 4, DONE = 5; reg [2:0] state, next; reg [7:0] left; integer k;
  function [15:0] crc8(input [15:0] c, input [7:0] d); integer i; reg [15:0] t; begin t = c ^ {d, 8'd0}; for (i = 0; i < 8; i = i + 1) t = t[15] ? (t << 1) ^ 16'h1021 : t << 1; crc8 = t; end endfunction
  task clear; begin crc <= 16'hffff; ok <= 0; left <= 0; end endtask
  task take(input [7:0] d); begin crc <= crc8(crc, d); left <= left - 1; end endtask
  always @* begin next = state; case (state) IDLE: if (vld && in[7:4] == 4'ha) next = HDR; HDR: if (vld) next = LEN; LEN: if (vld) next = in[3:0] == 0 ? CHK : PAY; PAY: if (vld && left == 1) next = CHK; CHK: if (vld) next = DONE; DONE: next = IDLE; default: next = IDLE; endcase end
  always @(posedge clk or negedge rst_n) if (!rst_n) state <= IDLE; else state <= next;
  always @(posedge clk or negedge rst_n) if (!rst_n) begin clear; len <= 0; end
    else case (state) IDLE: clear; LEN: if (vld) begin len <= in; left <= {4'd0, in[3:0]}; end PAY: if (vld) take(in); CHK: if (vld) ok <= crc[7:0] == in; default: ; endcase
  always @(posedge clk) begin : find first <= 4'd8; for (k = 0; k < 8; k = k + 1) if (in[k]) begin first <= k; disable find; end end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] l, sum; wire [15:0] c; wire [7:0] n; wire ok; wire [3:0] f; reg v;
  fsm x (.clk(clk), .rst_n(~rst), .in(l[31:24]), .vld(l[20]), .crc(c), .len(n), .ok(ok), .first(f));
  always @(posedge clk) if (rst) begin l <= 32'h1; sum <= 0; v <= 0; end else begin v <= 1; l <= l * 32'd1664525 + 32'd1013904223; if (v) sum <= {sum[30:0], sum[31]} ^ {c, n, 3'd0, ok, f}; end
  assign q = sum;
endmodule
