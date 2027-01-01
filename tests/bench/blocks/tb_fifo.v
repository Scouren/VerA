`timescale 1ns/1ps
// a bench of independent threads around a FIFO of two asynchronous clocks: driver, monitor, reference queue, time-out, back door into the design
module top;
  reg wclk, rclk, rst_n, winc, rinc; reg [31:0] wd; wire [31:0] rd; wire full, empty; integer n, wn, rn, err, seed; reg [31:0] ref_q [0:1023]; reg [31:0] sum; reg stop;
  afifo f (.wclk(wclk), .wrst_n(rst_n), .winc(winc), .wdata(wd), .wfull(full), .rclk(rclk), .rrst_n(rst_n), .rinc(rinc), .rdata(rd), .rempty(empty));
  initial begin wclk = 0; forever #5 wclk = ~wclk; end
  initial begin rclk = 0; forever #7 rclk = ~rclk; end
  initial begin if (!$value$plusargs("n=%d", n)) n = 1000; seed = 7; rst_n = 0; winc = 0; rinc = 0; wd = 1; wn = 0; rn = 0; err = 0; sum = 0; stop = 0; #42 rst_n = 1; end
  always @(posedge wclk) if (rst_n) begin
    if (winc && !full) begin ref_q[wn[9:0]] = wd; wn = wn + 1; end
    winc <= wd[4] | wd[9]; wd <= {wd[30:0], wd[31] ^ wd[21] ^ wd[1] ^ wd[0]}; end
  always @(posedge rclk) if (rst_n) begin
    if (rinc && !empty) begin if (rd !== ref_q[rn[9:0]]) begin err = err + 1; if (err < 5) $display("%0t mismatch %h %h", $time, rd, ref_q[rn[9:0]]); end rn = rn + 1; sum <= {sum[30:0], sum[31]} ^ rd; end
    rinc <= rn[1] | wd[2] | 1'b1; end
  initial begin @(posedge rst_n); repeat (n) @(posedge wclk); $display("%s %0d words, pointer %h", err ? "FAIL" : "PASS", rn, f.rbin); $display("%h", sum); $finish; end
endmodule
module sync2 #(parameter W = 5) (input clk, input rst_n, input [W-1:0] d, output reg [W-1:0] q);
  reg [W-1:0] m;
  always @(posedge clk or negedge rst_n) if (!rst_n) {q, m} <= 0; else {q, m} <= {m, d};
endmodule
module afifo #(parameter DW = 32, AW = 4) (
  input wclk, input wrst_n, input winc, input [DW-1:0] wdata, output reg wfull,
  input rclk, input rrst_n, input rinc, output [DW-1:0] rdata, output reg rempty);
  reg [DW-1:0] mem [0:(1<<AW)-1];
  reg [AW:0] wbin, wptr, rbin, rptr;
  wire [AW:0] wq2, rq2;
  wire [AW:0] wbinnext = wbin + (winc & ~wfull), wgraynext = (wbinnext >> 1) ^ wbinnext;
  wire [AW:0] rbinnext = rbin + (rinc & ~rempty), rgraynext = (rbinnext >> 1) ^ rbinnext;
  sync2 #(.W(AW+1)) s1 (.clk(wclk), .rst_n(wrst_n), .d(rptr), .q(wq2));
  sync2 #(.W(AW+1)) s2 (.clk(rclk), .rst_n(rrst_n), .d(wptr), .q(rq2));
  always @(posedge wclk) if (winc && !wfull) mem[wbin[AW-1:0]] <= wdata;
  assign rdata = mem[rbin[AW-1:0]];
  always @(posedge wclk or negedge wrst_n)
    if (!wrst_n) begin wbin <= 0; wptr <= 0; wfull <= 1'b0; end
    else begin wbin <= wbinnext; wptr <= wgraynext; wfull <= (wgraynext == {~wq2[AW:AW-1], wq2[AW-2:0]}); end
  always @(posedge rclk or negedge rrst_n)
    if (!rrst_n) begin rbin <= 0; rptr <= 0; rempty <= 1'b1; end
    else begin rbin <= rbinnext; rptr <= rgraynext; rempty <= (rgraynext == rq2); end
endmodule
