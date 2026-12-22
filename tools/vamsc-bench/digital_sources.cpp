// The Verilog designs the digital simulator is measured on (docs/notes/digital-dod.md),
// printed by `vamsc-bench --source dig-<kind>:N:CYCLES`.
//
//   dig-lfsr    N 32-bit LFSRs: one register and one output port each
//   dig-cpu     N pipelined accumulator machines: program counter, decoding, a register file with
//               forwarding, an ALU in `always @*`
//   dig-fifo    N FIFOs of 16 words: a memory, pointers, flags, pushes and pops that depend on data
//   dig-gates   N 16-bit ripple-carry accumulators from primitives, a flip-flop module per bit
//   dig-small   N chains of tiny modules (flip-flop with enable, multiplexer, inverter), mostly idle
//
// All are plain synthesisable Verilog-2005 with one clock and a synchronous reset, and nothing
// they print depends on an x or z, so any simulator can run them, two-state ones included:
//
//   module bench #(N) (input clk, input rst, input [31:0] sel, output [31:0] q);   // the design: q is part `sel`'s output
//   module top;   // the clock: 4 cycles of reset, CYCLES cycles, then the checksum over q of sel = 0 .. N-1
//
// A driver in another language replaces `top` and must print the same checksum:
// sum = 0; for sel in 0 .. N-1: sum = rotate_left(sum, 1) ^ q.
#include "digital_sources.h"

namespace vams::bench {
namespace {

std::string design(const char* parts, const std::string& module, size_t n, size_t cycles) {
  std::string s = std::to_string(n), c = std::to_string(cycles);
  return parts +
         ("module bench #(parameter N = " + s + ")(input clk, input rst, input [31:0] sel, output [31:0] q);\n"
          "  wire [31:0] out [0:N-1];\n  genvar i;\n"
          "  generate for (i = 0; i < N; i = i + 1) begin : g\n"
          "    " + module + " u(.clk(clk), .rst(rst), .seed(32'h1234567 + i), .q(out[i]));\n  end endgenerate\n"
          "  assign q = out[sel];\nendmodule\n"
          "module top;\n  parameter N = " + s + ", C = " + c + ";\n"
          "  reg clk, rst;\n  reg [31:0] sel, sum;\n  wire [31:0] q;\n  integer k;\n"
          "  bench #(.N(N)) dut(.clk(clk), .rst(rst), .sel(sel), .q(q));\n"
          "  initial begin\n    clk = 0; rst = 1; sel = 0;\n"
          "    repeat (4) begin #5 clk = 1; #5 clk = 0; end\n    rst = 0;\n"
          "    repeat (C) begin #5 clk = 1; #5 clk = 0; end\n    sum = 0;\n"
          "    for (k = 0; k < N; k = k + 1) begin\n      sel = k;\n      #1 sum = {sum[30:0], sum[31]} ^ q;\n    end\n"
          "    $display(\"%h\", sum);\n    $finish;\n  end\nendmodule\n");
}

const char* kLfsr = R"(module lfsr(input clk, input rst, input [31:0] seed, output [31:0] q);
  reg [31:0] r;
  always @(posedge clk) if (rst) r <= seed; else r <= {r[30:0], r[31] ^ r[21] ^ r[1] ^ r[0]};
  assign q = r;
endmodule
)";

const char* kCpu = R"(module alu(input [2:0] op, input [31:0] a, b, output reg [31:0] y);
  always @* case (op)
    3'd0: y = a + b;
    3'd1: y = a - b;
    3'd2: y = (a & b) + 32'h9e3779b9;
    3'd3: y = a | b;
    3'd4: y = a ^ b;
    3'd5: y = a << b[4:0];
    3'd6: y = {a[15:0], a[31:16]} ^ b;
    default: y = {31'b0, a < b};
  endcase
endmodule
module cpu(input clk, input rst, input [31:0] seed, output [31:0] q);
  reg [7:0] pc;
  reg [31:0] ir, a, b, r, rf [0:7];
  reg [2:0] op, rd, rdw;
  reg wen, wenw;
  wire [31:0] y;
  wire [2:0] rs1 = ir[5:3], rs2 = ir[8:6];
  integer i;
  always @(posedge clk)
    if (rst) begin pc <= seed[7:0]; ir <= 0; end
    else begin
      pc <= (ir[15:13] == 3'd7 && r[0]) ? pc + ir[12:9] : pc + 8'd1;
      ir <= {16'h0, pc[2:0], pc[7:3] ^ pc[4:0], pc} ^ (seed << pc[1:0]);
    end
  always @(posedge clk)
    if (rst) begin a <= 0; b <= 0; op <= 0; rd <= 0; wen <= 0; end
    else begin
      a <= (wen && rd == rs1) ? y : (wenw && rdw == rs1) ? r : rf[rs1];
      b <= ir[9] ? {24'b0, ir[15:8]} : (wen && rd == rs2) ? y : (wenw && rdw == rs2) ? r : rf[rs2];
      op <= ir[2:0]; rd <= ir[12:10]; wen <= ir[1] | ir[4];
    end
  alu u_alu(.op(op), .a(a), .b(b), .y(y));
  always @(posedge clk)
    if (rst) begin r <= 0; rdw <= 0; wenw <= 0; for (i = 0; i < 8; i = i + 1) rf[i] <= seed + i; end
    else begin
      r <= y; rdw <= rd; wenw <= wen;
      if (wenw) rf[rdw] <= r;
    end
  assign q = r ^ {24'b0, pc};
endmodule
)";

const char* kFifo = R"(module fifo #(parameter W = 32, D = 4)(input clk, input rst, input push, input pop, input [W-1:0] din, output [W-1:0] dout, output full, empty);
  reg [W-1:0] mem [0:(1<<D)-1];
  reg [D:0] wp, rp;
  assign empty = wp == rp;
  assign full = wp[D] != rp[D] && wp[D-1:0] == rp[D-1:0];
  assign dout = mem[rp[D-1:0]];
  always @(posedge clk)
    if (rst) begin wp <= 0; rp <= 0; end
    else begin
      if (push && !full) begin mem[wp[D-1:0]] <= din; wp <= wp + 1'b1; end
      if (pop && !empty) rp <= rp + 1'b1;
    end
endmodule
module lane(input clk, input rst, input [31:0] seed, output [31:0] q);
  reg [31:0] s, sum;
  wire [31:0] d;
  wire full, empty;
  wire push = s[0] | s[5], pop = s[3] & s[7] | s[11];
  always @(posedge clk)
    if (rst) begin s <= seed; sum <= 0; end
    else begin
      s <= {s[30:0], s[31] ^ s[21] ^ s[1] ^ s[0]};
      if (pop && !empty) sum <= sum + d;
    end
  fifo #(32, 4) f(.clk(clk), .rst(rst), .push(push), .pop(pop), .din(s), .dout(d), .full(full), .empty(empty));
  assign q = sum;
endmodule
)";

const char* kGates = R"(module dff(input clk, input rst, input d, output reg q);
  always @(posedge clk) if (rst) q <= 1'b0; else q <= d;
endmodule
module fa(input a, b, c, output s, co);
  wire p, g, t;
  xor (p, a, b); xor (s, p, c); and (g, a, b); and (t, p, c); or (co, g, t);
endmodule
module acc16(input clk, input rst, input [31:0] seed, output [31:0] q);
  wire [15:0] r, s, b;
  wire [16:0] c;
  buf (c[0], seed[16]);
  genvar i;
  generate for (i = 0; i < 16; i = i + 1) begin : bitn
    xor (b[i], seed[i], r[(i + 5) % 16]);
    fa f(.a(r[i]), .b(b[i]), .c(c[i]), .s(s[i]), .co(c[i+1]));
    dff d(.clk(clk), .rst(rst), .d(s[i]), .q(r[i]));
  end endgenerate
  assign q = {15'b0, c[16], r};
endmodule
)";

const char* kSmall = R"(module dffe(input clk, input rst, input en, input d, output reg q);
  always @(posedge clk) if (rst) q <= 1'b0; else if (en) q <= d;
endmodule
module mux2(input s, input a, b, output y);
  assign y = s ? b : a;
endmodule
module inv(input a, output y);
  assign y = ~a;
endmodule
module chain(input clk, input rst, input [31:0] seed, output [31:0] q);
  wire [32:0] t;
  reg [7:0] cnt;
  always @(posedge clk) if (rst) cnt <= seed[7:0]; else cnt <= cnt + 8'd1;
  wire en = cnt[2:0] == 3'd0;
  assign t[0] = cnt[7] ^ t[32];
  genvar i;
  generate for (i = 0; i < 32; i = i + 1) begin : st
    wire m, n;
    inv u_inv(.a(t[i]), .y(n));
    mux2 u_mux(.s(seed[i % 32]), .a(t[i]), .b(n), .y(m));
    dffe u_ff(.clk(clk), .rst(rst), .en(en), .d(m), .q(t[i+1]));
  end endgenerate
  assign q = t[32:1];
endmodule
)";

}  // namespace

std::string digitalSource(const std::string& spec) {
  size_t a = spec.find(':'), b = a == std::string::npos ? a : spec.find(':', a + 1);
  std::string kind = spec.substr(0, a);
  size_t n = a == std::string::npos ? 64 : std::stoul(spec.substr(a + 1)), cycles = b == std::string::npos ? 2000 : std::stoul(spec.substr(b + 1));
  if (kind == "dig-lfsr") return design(kLfsr, "lfsr", n, cycles);
  if (kind == "dig-cpu") return design(kCpu, "cpu", n, cycles);
  if (kind == "dig-fifo") return design(kFifo, "lane", n, cycles);
  if (kind == "dig-gates") return design(kGates, "acc16", n, cycles);
  if (kind == "dig-small") return design(kSmall, "chain", n, cycles);
  return {};
}

}  // namespace vams::bench
