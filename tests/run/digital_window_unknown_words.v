//@ args: --run
// A clock loop is run in windows, as long as nothing else is due. While a memory has words that nobody has written, a window is twice as
// long as the one before, up to a limit: without it the 59th here was of no length, and the time stood still.
module fifo
    #(parameter W = 32, D = 4)
    (input clk,
     input rst,
     input push,
     input pop,
     input [W - 1 : 0] din,
     output [W - 1 : 0] dout,
     output full, empty);
  reg [W - 1 : 0] mem[0 : (2 << D) - 1];
  reg [D : 0] wp, rp;
  assign empty = wp == rp;
  assign full = wp[D] != rp[D] && wp[D - 1 : 0] == rp[D - 1 : 0];
  assign dout = mem[rp[D - 1 : 0]];
  always @(posedge clk)
    if (rst) begin
      wp <= 0;
      rp <= 0;
    end else begin
      if (push && !full) begin
        mem[wp[D - 1 : 0]] <= din;
        wp <= wp + 1'b1;
      end
      if (pop && !empty) rp <= rp + 1'b1;
    end
endmodule
module lane
    (input clk,
     input rst,
     input [31 : 0] seed,
     output [31 : 0] q);
  reg [31 : 0] s, sum;
  wire [31 : 0] d;
  wire full, empty;
  wire push = s[0] | s[5], pop = s[3] & s[7] | s[11];
  always @(posedge clk)
    if (rst) begin
      s <= seed;
      sum <= 0;
    end else begin
      s <= {s[30 : 0], s[31] ^ s[21] ^ s[1] ^ s[0]};
      if (pop && !empty) sum <= sum + d;
    end
  fifo #(32,
         4)
      f(.clk(clk),
        .rst(rst),
        .push(push),
        .pop(pop),
        .din(s),
        .dout(d),
        .full(full),
        .empty(empty));
  assign q = sum;
endmodule
module bench
    #(parameter N = 2)
    (input clk,
     input rst,
     input [31 : 0] sel,
     output [31 : 0] q);
  wire [31 : 0] out[0 : N - 1];
  genvar i;
  generate
    for (i = 0; i < N; i = i + 1) begin : g
      lane u(.clk(clk),
             .rst(rst),
             .seed(32'h1234567 + i),
             .q(out[i]));
    end
  endgenerate
  assign q = out[sel];
endmodule
module top;
  parameter N = 2, C = 2000;
  reg clk, rst;
  reg [31 : 0] sel, sum;
  wire [31 : 0] q;
  integer k;
  reg tick;
  initial begin
    tick = 0;
    forever
      #195 tick = ~tick;
  end
  bench #(.N(N))
      dut(.clk(clk),
          .rst(rst),
          .sel(sel),
          .q(q));
  initial begin
    clk = 0;
    rst = 1;
    sel = 0;
    repeat (4) begin
      #5 clk = 1;
      #5 clk = 0;
    end
    rst = 0;
    repeat (C) begin
      #5 clk = 1;
      #5 clk = 0;
    end
    sum = 0;
    for (k = 0; k < N; k = k + 1) begin
      sel = k;
      #1 sum = {sum[30 : 0], sum[31]} ^ q;
    end
    $display("%h at %0t", sum, $time);
    $finish;
  end
endmodule
