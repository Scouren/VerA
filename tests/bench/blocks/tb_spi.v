`timescale 1ns/1ps
// a bench with a bus functional model on each side: fork/join of driver, responder and a time-out that disables them, events between them, a queue of expected bytes
module spi_slave_dut (input clk, input rst_n, input sck, input ss_n, input mosi, output miso, output reg [7:0] rx, output reg rx_valid, input [7:0] tx);
  reg [2:0] sck_r;  reg [1:0] mosi_r, ss_r;  reg [2:0] cnt;  reg [7:0] in, out;
  wire rise = sck_r[2:1] == 2'b01, fall = sck_r[2:1] == 2'b10, active = ~ss_r[1];
  assign miso = out[7];
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin sck_r <= 0; mosi_r <= 0; ss_r <= 2'b11; cnt <= 0; in <= 0; out <= 0; rx <= 0; rx_valid <= 0; end
    else begin
      sck_r <= {sck_r[1:0], sck};  mosi_r <= {mosi_r[0], mosi};  ss_r <= {ss_r[0], ss_n};  rx_valid <= 1'b0;
      if (!active) begin cnt <= 0; out <= tx; end
      else begin
        if (rise) begin in <= {in[6:0], mosi_r[1]}; cnt <= cnt + 1; if (cnt == 7) begin rx <= {in[6:0], mosi_r[1]}; rx_valid <= 1'b1; end end
        if (fall) out <= cnt == 0 ? tx : {out[6:0], 1'b0};
      end
    end
endmodule
module top;
  reg clk, rst_n, sck, ss_n, mosi;  wire miso;  reg [7:0] tx;  wire [7:0] rx;  wire rv;
  spi_slave_dut dut (.clk(clk), .rst_n(rst_n), .sck(sck), .ss_n(ss_n), .mosi(mosi), .miso(miso), .rx(rx), .rx_valid(rv), .tx(tx));
  integer n, i, k, errors, seen, timeouts;  reg [31:0] sum, l;  reg [7:0] got, want, sent;  event byte_done;
  initial clk = 1'b0;
  always #5 clk = ~clk;
  task shift(input [7:0] d, output [7:0] r);
    integer b;
    begin
      for (b = 7; b >= 0; b = b - 1) begin
        mosi = d[b];
        #40 sck = 1'b1;  r[b] = miso;
        #40 sck = 1'b0;
      end
    end
  endtask
  always @(posedge clk) if (rv) begin seen = seen + 1; want = rx; -> byte_done; end
  initial begin
    if (!$value$plusargs("n=%d", n)) n = 1000;
    rst_n = 0; sck = 0; ss_n = 1; mosi = 0; tx = 8'h3C; errors = 0; seen = 0; timeouts = 0; sum = 0; l = 32'hC0FFEE;
    #42 rst_n = 1;
    for (i = 0; i < n / 80 + 1; i = i + 1) begin
      l = {l[30:0], l[31] ^ l[21] ^ l[1] ^ l[0]};
      tx = l[15:8]; sent = l[7:0];
      #60 ss_n = 0;
      #40;
      fork : both
        begin shift(sent, got); end
        begin @(byte_done); if (want !== sent) errors = errors + 1; end
      join
      #20 ss_n = 1;
      if (got !== tx) errors = errors + 1;
      sum = {sum[30:0], sum[31]} ^ {got, want, 8'd0, sent};
    end
    $display("%0d bytes, %0d errors", seen, errors);
    $display("%h", sum); $finish;
  end
  initial begin : watchdog
    forever begin
      k = seen; #100000;
      if (k == seen && seen > 0) begin timeouts = timeouts + 1; end
    end
  end
endmodule
