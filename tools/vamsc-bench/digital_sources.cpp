// The Verilog designs the digital simulator is measured on (docs/notes/digital-dod.md),
// printed by `vamsc-bench --source dig-<kind>:N:CYCLES`.
//
//   dig-lfsr    N 32-bit LFSRs: one register and one output port each
//   dig-cpu     N pipelined accumulator machines: program counter, decoding, a register file with
//               forwarding, an ALU in `always @*`
//   dig-fifo    N FIFOs of 16 words: a memory, pointers, flags, pushes and pops that depend on data
//   dig-gates   N 16-bit ripple-carry accumulators from primitives, a flip-flop module per bit
//   dig-soc     N systems of one processor, a memory and eleven different peripherals (use N = 1)
//   dig-small   N chains of tiny modules (flip-flop with enable, multiplexer, inverter), mostly idle
//
// `dig-obs-<kind>`: the bench reads q after every cycle, as a test bench does (sel = 0);
// `dig-drv-<kind>`: and moves sel on before every edge.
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

enum class Bench { Free, Watched, Driven };
std::string design(const char* parts, const std::string& module, size_t n, size_t cycles, Bench bench) {
  std::string s = std::to_string(n), c = std::to_string(cycles);
  const std::string loop =
      bench == Bench::Free ? "    repeat (C) begin #5 clk = 1; #5 clk = 0; end\n    sum = 0;\n"
      : bench == Bench::Watched
          ? "    sum = 0;\n    repeat (C) begin #5 clk = 1; #5 clk = 0; sum = {sum[30:0], sum[31]} ^ q; end\n"
          : "    sum = 0;\n    repeat (C) begin #5 clk = 1; #5 clk = 0; sum = {sum[30:0], sum[31]} ^ q; sel = sel + 1 "
            "< N ? sel + 1 : 0; end\n";
  return parts +
         ("module bench #(parameter N = " + s +
          ")(input clk, input rst, input [31:0] sel, output [31:0] q);\n"
          "  wire [31:0] out [0:N-1];\n  genvar i;\n"
          "  generate for (i = 0; i < N; i = i + 1) begin : g\n"
          "    " +
          module +
          " u(.clk(clk), .rst(rst), .seed(32'h1234567 + i), .q(out[i]));\n  end endgenerate\n"
          "  assign q = out[sel];\nendmodule\n"
          "module top;\n  parameter N = " +
          s + ", C = " + c +
          ";\n"
          "  reg clk, rst;\n  reg [31:0] sel, sum;\n  wire [31:0] q;\n  integer k;\n"
          "  bench #(.N(N)) dut(.clk(clk), .rst(rst), .sel(sel), .q(q));\n"
          "  initial begin\n    clk = 0; rst = 1; sel = 0;\n"
          "    repeat (4) begin #5 clk = 1; #5 clk = 0; end\n    rst = 0;\n" +
          loop +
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

const char* kFifo =
    R"(module fifo #(parameter W = 32, D = 4)(input clk, input rst, input push, input pop, input [W-1:0] din, output [W-1:0] dout, output full, empty);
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

// One system on a chip, no two parts alike: a small processor (fetch from a program held in a
// function of the address, decode, register file, ALU, load and store), data memory, and
// peripherals on its bus: timer, serial port, CRC, iterative divider, pipelined multiplier,
// arbiter, interrupt controller, FIR filter, FIFO, debouncer, pulse-width modulator.
const char* kSoc = R"(module prog(input [7:0] a, input [31:0] seed, output reg [31:0] i);
  // op[31:28] rd[27:23] rs[22:18] rt[17:13] imm[12:0]
  always @* case (a[4:0])
    5'd0: i = {4'd1, 5'd1, 5'd0, 5'd0, seed[12:0]};
    5'd1: i = {4'd1, 5'd2, 5'd1, 5'd0, 13'd77};
    5'd2: i = {4'd0, 5'd3, 5'd1, 5'd2, 13'd0};
    5'd3: i = {4'd2, 5'd4, 5'd3, 5'd1, 13'd0};
    5'd4: i = {4'd3, 5'd5, 5'd4, 5'd3, 13'd0};
    5'd5: i = {4'd8, 5'd0, 5'd3, 5'd4, 13'd16};
    5'd6: i = {4'd7, 5'd6, 5'd3, 5'd0, 13'd16};
    5'd7: i = {4'd4, 5'd7, 5'd6, 5'd5, 13'd0};
    5'd8: i = {4'd5, 5'd8, 5'd7, 5'd2, 13'd3};
    5'd9: i = {4'd8, 5'd0, 5'd0, 5'd8, 13'h1004};
    5'd10: i = {4'd7, 5'd9, 5'd0, 5'd0, 13'h1008};
    5'd11: i = {4'd8, 5'd0, 5'd0, 5'd9, 13'h100c};
    5'd12: i = {4'd7, 5'd10, 5'd0, 5'd0, 13'h1010};
    5'd13: i = {4'd8, 5'd0, 5'd0, 5'd10, 13'h1014};
    5'd14: i = {4'd7, 5'd11, 5'd0, 5'd0, 13'h1018};
    5'd15: i = {4'd0, 5'd12, 5'd11, 5'd10, 13'd0};
    5'd16: i = {4'd6, 5'd13, 5'd12, 5'd9, 13'd0};
    5'd17: i = {4'd8, 5'd0, 5'd0, 5'd13, 13'h101c};
    5'd18: i = {4'd9, 5'd0, 5'd13, 5'd12, 13'd3};
    5'd19: i = {4'd1, 5'd14, 5'd14, 5'd0, 13'd1};
    5'd20: i = {4'd3, 5'd15, 5'd14, 5'd13, 13'd0};
    5'd21: i = {4'd8, 5'd0, 5'd14, 5'd15, 13'd64};
    5'd22: i = {4'd7, 5'd16, 5'd14, 5'd0, 13'd63};
    5'd23: i = {4'd0, 5'd1, 5'd16, 5'd15, 13'd0};
    5'd24: i = {4'd7, 5'd17, 5'd0, 5'd0, 13'h1020};
    5'd25: i = {4'd3, 5'd1, 5'd1, 5'd17, 13'd0};
    default: i = {4'd10, 5'd0, 5'd0, 5'd0, 13'd1};
  endcase
endmodule
module core(input clk, input rst, input [31:0] seed, input irq, output [31:0] addr, output [31:0] wdata, output we, output re, input [31:0] rdata, output [31:0] trace);
  reg [7:0] pc, epc;
  reg [31:0] ir, x [0:31], r;
  reg valid, inirq;
  wire [31:0] insn;
  prog rom(.a(pc), .seed(seed), .i(insn));
  wire [3:0] op = ir[31:28];
  wire [4:0] rd = ir[27:23];
  wire [31:0] a = x[ir[22:18]], b = x[ir[17:13]];
  wire [31:0] imm = {{19{ir[12]}}, ir[12:0]};
  assign addr = {19'b0, ir[12:0]} + (ir[12] ? 32'd0 : {24'b0, a[7:0]});
  assign wdata = b;
  assign we = valid && op == 4'd8, re = valid && op == 4'd7;
  integer k;
  always @* case (op)
    4'd0: r = a + b;
    4'd1: r = a + imm;
    4'd2: r = a - b;
    4'd3: r = a ^ b;
    4'd4: r = (a & b) | (~a & {b[15:0], b[31:16]});
    4'd5: r = (a << imm[4:0]) | (b >> 3);
    4'd6: r = $signed(a) < $signed(b) ? a : b;
    4'd7: r = rdata;
    default: r = 32'd0;
  endcase
  always @(posedge clk)
    if (rst) begin
      pc <= 0; ir <= 32'hF0000000; valid <= 0; inirq <= 0; epc <= 0;
      for (k = 0; k < 32; k = k + 1) x[k] <= seed ^ k;
    end else begin
      ir <= insn; valid <= 1;
      pc <= pc + 8'd1;
      if (valid && op <= 4'd7 && rd != 0) x[rd] <= r;
      if (valid && op == 4'd9 && a != b) begin pc <= ir[7:0]; valid <= 0; end
      if (valid && op == 4'd10) begin pc <= inirq ? epc : ir[7:0]; inirq <= 0; valid <= 0; end
      if (irq && !inirq && valid && op < 4'd7) begin epc <= pc; pc <= 8'd19; inirq <= 1; valid <= 0; end
    end
  assign trace = r ^ {pc, 15'b0, valid, epc};
endmodule
module timer(input clk, input rst, input we, input [31:0] d, output reg tick, output reg [15:0] cnt);
  reg [15:0] limit;
  always @(posedge clk)
    if (rst) begin cnt <= 0; limit <= 16'd97; tick <= 0; end
    else begin
      tick <= cnt == limit;
      cnt <= cnt == limit ? 16'd0 : cnt + 16'd1;
      if (we) limit <= {10'b1, d[5:0]};
    end
endmodule
module uart(input clk, input rst, input start, input [7:0] d, output reg tx, output busy, output reg [7:0] echo);
  reg [3:0] n; reg [9:0] sh; reg [2:0] div; reg [7:0] rx;
  assign busy = n != 0;
  always @(posedge clk)
    if (rst) begin n <= 0; sh <= 10'h3ff; div <= 0; tx <= 1; rx <= 0; echo <= 0; end
    else begin
      div <= div + 3'd1;
      if (start && !busy) begin n <= 4'd10; sh <= {1'b1, d, 1'b0}; div <= 0; end
      else if (busy && div == 3'd7) begin
        tx <= sh[0]; sh <= {1'b1, sh[9:1]}; n <= n - 4'd1; rx <= {tx, rx[7:1]};
        if (n == 4'd1) echo <= rx;
      end
    end
endmodule
module crc(input clk, input rst, input en, input [7:0] d, output reg [31:0] c);
  reg [31:0] n; integer i;
  always @* begin
    n = c ^ {24'b0, d};
    for (i = 0; i < 8; i = i + 1) n = n[0] ? (n >> 1) ^ 32'hEDB88320 : n >> 1;
  end
  always @(posedge clk) if (rst) c <= 32'hffffffff; else if (en) c <= n;
endmodule
module divider(input clk, input rst, input go, input [31:0] a, input [15:0] b, output reg [31:0] q, output reg busy);
  reg [31:0] num; reg [16:0] rem; reg [5:0] n; reg [15:0] den;
  wire [17:0] t = {rem, num[31]} - {2'b0, den};
  always @(posedge clk)
    if (rst) begin q <= 0; busy <= 0; num <= 0; rem <= 0; n <= 0; den <= 1; end
    else if (!busy) begin if (go) begin num <= a; den <= b | 16'd1; rem <= 0; n <= 6'd32; busy <= 1; end end
    else if (n == 0) begin q <= num; busy <= 0; end
    else begin
      n <= n - 6'd1;
      rem <= t[17] ? {rem[15:0], num[31]} : t[16:0];
      num <= {num[30:0], ~t[17]};
    end
endmodule
module mul(input clk, input rst, input [31:0] a, b, output reg [31:0] p);
  reg [31:0] a1, b1; reg [31:0] lo; reg [31:0] mid;
  always @(posedge clk)
    if (rst) begin a1 <= 0; b1 <= 0; lo <= 0; mid <= 0; p <= 0; end
    else begin
      a1 <= a; b1 <= b;
      lo <= a1[15:0] * b1[15:0];
      mid <= a1[31:16] * b1[15:0] + a1[15:0] * b1[31:16];
      p <= lo + {mid[15:0], 16'b0};
    end
endmodule
module arbiter(input clk, input rst, input [3:0] req, output reg [3:0] gnt, output reg [15:0] waits);
  reg [1:0] last; reg [3:0] g; reg [1:0] j; integer i;
  always @* begin
    g = 4'b0;
    for (i = 1; i <= 4; i = i + 1) begin
      j = last + i[1:0];
      if (g == 4'b0 && req[j]) g[j] = 1'b1;
    end
  end
  always @(posedge clk)
    if (rst) begin gnt <= 0; last <= 0; waits <= 0; end
    else begin
      gnt <= g;
      casez (g) 4'b1???: last <= 2'd3; 4'b01??: last <= 2'd2; 4'b001?: last <= 2'd1; 4'b0001: last <= 2'd0; default: ; endcase
      waits <= waits + {15'b0, |(req & ~g)};
    end
endmodule
module intc(input clk, input rst, input [3:0] src, input ack, output reg irq, output reg [1:0] id);
  reg [3:0] pend;
  always @(posedge clk)
    if (rst) begin pend <= 0; irq <= 0; id <= 0; end
    else begin
      pend <= (pend | src) & ~(ack ? 4'd1 << id : 4'd0);
      irq <= |pend;
      if (pend[0]) id <= 2'd0; else if (pend[1]) id <= 2'd1; else if (pend[2]) id <= 2'd2; else id <= 2'd3;
    end
endmodule
module fir(input clk, input rst, input en, input signed [15:0] d, output reg signed [31:0] y);
  reg signed [15:0] z0, z1, z2, z3;
  always @(posedge clk)
    if (rst) begin z0 <= 0; z1 <= 0; z2 <= 0; z3 <= 0; y <= 0; end
    else if (en) begin
      z0 <= d; z1 <= z0; z2 <= z1; z3 <= z2;
      y <= d * 16'sd3 - z0 * 16'sd7 + z1 * 16'sd19 - z2 * 16'sd7 + z3 * 16'sd3;
    end
endmodule
module queue8(input clk, input rst, input push, pop, input [31:0] d, output [31:0] h, output full, empty);
  reg [31:0] m [0:7]; reg [2:0] w, r; reg [3:0] n; integer i;
  assign h = m[r], full = n == 4'd8, empty = n == 4'd0;
  wire pu = push & ~full, po = pop & ~empty;
  always @(posedge clk)
    if (rst) begin w <= 0; r <= 0; n <= 0; for (i = 0; i < 8; i = i + 1) m[i] <= 0; end
    else begin
      if (pu) begin m[w] <= d; w <= w + 3'd1; end
      if (po) r <= r + 3'd1;
      n <= n + {3'b0, pu} - {3'b0, po};
    end
endmodule
module pwm(input clk, input rst, input [7:0] duty, output reg o, output reg [11:0] edges);
  reg [7:0] c;
  always @(posedge clk)
    if (rst) begin c <= 0; o <= 0; edges <= 0; end
    else begin c <= c + 8'd1; o <= c < duty; if (o != (c < duty)) edges <= edges + 12'd1; end
endmodule
module debounce(input clk, input rst, input i, output reg o);
  reg [1:0] s; reg [3:0] n;
  always @(posedge clk)
    if (rst) begin s <= 0; n <= 0; o <= 0; end
    else begin s <= {s[0], i}; if (s[1] == o) n <= 0; else begin n <= n + 4'd1; if (n == 4'd9) o <= s[1]; end end
endmodule
module soc(input clk, input rst, input [31:0] seed, output [31:0] q);
  wire [31:0] addr, wdata, trace, crcv, quo, prod, y, head;
  wire we, re, irq, tick, tx, ubusy, dbusy, full, empty, deb, po;
  wire [15:0] cnt, waits; wire [7:0] echo; wire [3:0] gnt; wire [1:0] id; wire [11:0] edges;
  reg [31:0] rdata, sig; reg [31:0] ram [0:255]; reg [7:0] init; reg ready;
  wire io = addr[12];
  wire [3:0] sel = addr[5:2];
  core cpu(.clk(clk), .rst(rst | ~ready), .seed(seed), .irq(irq), .addr(addr), .wdata(wdata), .we(we), .re(re), .rdata(rdata), .trace(trace));
  always @* begin
    rdata = ram[addr[7:0]];
    if (io) case (sel)
      4'd1: rdata = {16'b0, cnt};
      4'd2: rdata = crcv;
      4'd3: rdata = {23'b0, ubusy, echo};
      4'd4: rdata = quo;
      4'd5: rdata = prod;
      4'd6: rdata = {waits, 10'b0, gnt, id};
      4'd7: rdata = y;
      4'd8: rdata = head;
      default: rdata = {20'b0, edges};
    endcase
  end
  always @(posedge clk)
    if (rst) begin init <= 0; ready <= 0; end
    else if (!ready) begin ram[init] <= {init, ~init, init, init}; init <= init + 8'd1; ready <= init == 8'd255; end
    else if (we && !io) ram[addr[7:0]] <= wdata;
  timer u_t(.clk(clk), .rst(rst), .we(we && io && sel == 4'd1), .d(wdata), .tick(tick), .cnt(cnt));
  crc u_c(.clk(clk), .rst(rst), .en(we), .d(wdata[7:0]), .c(crcv));
  uart u_u(.clk(clk), .rst(rst), .start(we && io && sel == 4'd3), .d(wdata[7:0]), .tx(tx), .busy(ubusy), .echo(echo));
  divider u_d(.clk(clk), .rst(rst), .go(we && io && sel == 4'd5), .a(wdata), .b(crcv[15:0]), .q(quo), .busy(dbusy));
  mul u_m(.clk(clk), .rst(rst), .a(wdata), .b(crcv), .p(prod));
  arbiter u_a(.clk(clk), .rst(rst), .req({tick, ubusy, dbusy, we}), .gnt(gnt), .waits(waits));
  intc u_i(.clk(clk), .rst(rst), .src({deb, tick, ~dbusy & cnt[6], ~empty}), .ack(re && io), .irq(irq), .id(id));
  fir u_f(.clk(clk), .rst(rst), .en(cnt[0]), .d(wdata[15:0]), .y(y));
  queue8 u_q(.clk(clk), .rst(rst), .push(we && !io), .pop(tick | gnt[0]), .d(wdata ^ quo), .h(head), .full(full), .empty(empty));
  pwm u_p(.clk(clk), .rst(rst), .duty(crcv[7:0]), .o(po), .edges(edges));
  debounce u_b(.clk(clk), .rst(rst), .i(po ^ tx), .o(deb));
  always @(posedge clk) if (rst) sig <= 0; else sig <= {sig[30:0], sig[31]} ^ trace ^ {31'b0, tx} ^ y;
  assign q = sig;
endmodule
)";

}  // namespace

std::string digitalSource(const std::string& spec) {
  size_t a = spec.find(':'), b = a == std::string::npos ? a : spec.find(':', a + 1);
  std::string kind = spec.substr(0, a);
  size_t n = a == std::string::npos ? 64 : std::stoul(spec.substr(a + 1)),
         cycles = b == std::string::npos ? 2000 : std::stoul(spec.substr(b + 1));
  Bench bench = Bench::Free;
  if (kind.starts_with("dig-obs-"))
    bench = Bench::Watched, kind.erase(4, 4);
  else if (kind.starts_with("dig-drv-"))
    bench = Bench::Driven, kind.erase(4, 4);
  const struct {
    const char *kind, *text, *cell;
  } designs[] = {{"dig-lfsr", kLfsr, "lfsr"},    {"dig-cpu", kCpu, "cpu"}, {"dig-fifo", kFifo, "lane"},
                 {"dig-gates", kGates, "acc16"}, {"dig-soc", kSoc, "soc"}, {"dig-small", kSmall, "chain"}};
  for (const auto& d : designs)
    if (kind == d.kind) return design(d.text, d.cell, n, cycles, bench);
  return {};
}

}  // namespace vams::bench
