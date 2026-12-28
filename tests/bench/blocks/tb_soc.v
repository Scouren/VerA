`timescale 1ns/1ns
// two bus masters in tasks that wait for a slave's ready with a time-out by disable, an arbiter, a semaphore made of events, a monitor per bus, $random waits
module slave (input clk, input rst, input sel, input wr, input [7:0] addr, input [31:0] wdata, output reg [31:0] rdata, output reg ready);
  reg [31:0] mem [0:255];  reg [1:0] w;  integer i;
  initial for (i = 0; i < 256; i = i + 1) mem[i] = i * 32'h10203;
  always @(posedge clk)
    if (rst) begin ready <= 0; w <= 0; rdata <= 0; end
    else begin
      ready <= 0;
      if (sel && !ready) begin
        if (w == addr[1:0]) begin ready <= 1; w <= 0; if (wr) mem[addr] <= wdata; else rdata <= mem[addr]; end
        else w <= w + 1;
      end
    end
endmodule
module arbiter (input clk, input rst, input [1:0] req, output reg [1:0] gnt);
  always @(posedge clk)
    if (rst) gnt <= 2'b00;
    else if (gnt == 0 || !(|(gnt & req))) gnt <= req[0] && !(gnt[0] && req[1]) ? 2'b01 : req[1] ? 2'b10 : 2'b00;
endmodule
module top;
  reg clk = 0, rst = 1;  reg [1:0] req = 0;  wire [1:0] gnt;  wire [31:0] rdata;  wire ready;
  reg s0 = 0, s1 = 0, w0 = 0, w1 = 0;  reg [7:0] a0 = 0, a1 = 0;  reg [31:0] d0 = 0, d1 = 0;
  wire sel = gnt[0] ? s0 : gnt[1] ? s1 : 1'b0, wr = gnt[1] ? w1 : w0;  wire [7:0] addr = gnt[1] ? a1 : a0;  wire [31:0] wdata = gnt[1] ? d1 : d0;
  slave u_s (.clk(clk), .rst(rst), .sel(sel), .wr(wr), .addr(addr), .wdata(wdata), .rdata(rdata), .ready(ready));
  arbiter u_a (.clk(clk), .rst(rst), .req(req), .gnt(gnt));
  integer n, i, j, accesses = 0, late = 0;  reg [31:0] sum = 0, sum1 = 0, l0 = 1, l1 = 2, r0, r1;  event go, done0, done1;
  always #5 clk = ~clk;
  task access0(input wr_i, input [7:0] ad, input [31:0] da, output [31:0] q);
    begin
      #1 req[0] = 1; @(posedge clk); while (!gnt[0]) @(posedge clk);
      #1 s0 = 1; w0 = wr_i; a0 = ad; d0 = da;
      begin : wait0
        repeat (12) begin @(posedge clk); #1 if (ready) disable wait0; end
        late = late + 1;
      end
      q = rdata; s0 = 0; req[0] = 0; @(posedge clk);
    end
  endtask
  task access1(input wr_i, input [7:0] ad, input [31:0] da, output [31:0] q);
    begin
      #1 req[1] = 1; @(posedge clk); while (!gnt[1]) @(posedge clk);
      #1 s1 = 1; w1 = wr_i; a1 = ad; d1 = da;
      wait (ready); q = rdata; #1 s1 = 0; req[1] = 0; @(posedge clk);
    end
  endtask
  always @(posedge clk) if (ready) accesses = accesses + 1;
  initial begin
    if (!$value$plusargs("n=%d", n)) n = 1000;
    repeat (3) @(posedge clk); #1 rst = 0;
    -> go;
    for (i = 0; i < n / 16 + 1; i = i + 1) begin
      l0 = l0 * 32'd1664525 + 32'd1013904223; access0(l0[30], l0[15:8], l0, r0); sum = {sum[30:0], sum[31]} ^ r0; repeat (l0[21:20]) @(posedge clk);
    end
    -> done0;
  end
  initial begin
    @(go);
    for (j = 0; j < n / 16 + 1; j = j + 1) begin
      l1 = l1 * 32'd1664525 + 32'd1013904223; access1(l1[30], l1[17:10], l1, r1); sum1 = {sum1[30:0], sum1[31]} + r1; repeat (l1[22:20]) @(posedge clk);
    end
    -> done1;
  end
  initial begin
    fork @(done0); @(done1); join
    $display("%0d accesses, %0d late", accesses, late); $display("%h", sum ^ sum1); $finish;
  end
endmodule
