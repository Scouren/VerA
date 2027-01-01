// asynchronous FIFO with Gray pointers, as in the well-known papers: two clocks, asynchronous resets, two-stage synchronisers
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
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  // the read clock is slower: clk / 3 with both edges of a counter
  reg [1:0] div; reg rclk; initial begin div = 0; rclk = 0; end   // it runs during the reset: a program with two states sees no edge from x
  always @(posedge clk) begin div <= div == 2 ? 0 : div + 1; rclk <= div[1]; end
  reg [31:0] lfsr, sum, rl; wire full, empty; wire [31:0] rdata;
  wire winc = lfsr[3] | lfsr[7];
  always @(posedge clk) if (rst) lfsr <= 32'h1234567; else if (!full) lfsr <= {lfsr[30:0], lfsr[31]^lfsr[21]^lfsr[1]^lfsr[0]};
  afifo f (.wclk(clk), .wrst_n(~rst), .winc(winc), .wdata(lfsr), .wfull(full), .rclk(rclk), .rrst_n(~rst), .rinc(~empty), .rdata(rdata), .rempty(empty));
  always @(posedge rclk or posedge rst) if (rst) sum <= 0; else if (!empty) sum <= {sum[30:0], sum[31]} ^ rdata;
  assign q = sum;
endmodule
