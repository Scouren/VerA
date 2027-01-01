`timescale 1ns/1ns
// a test bench as it is usually written: clock by always, reset, tasks that wait for edges, fork/join, events, wait, a scoreboard, $readmemh, plusargs
module top;
  reg clk, rst_n; reg [7:0] vec [0:255]; reg [7:0] exp [0:255]; reg [7:0] b; reg dv; wire tx, act, done, rv; wire [7:0] rd;
  integer n, errors, got, i; reg [31:0] sum; event sent; reg [31:0] seed;
  uart_tx #(.CLKS(8)) t (.clk(clk), .rst_n(rst_n), .tx_dv(dv), .tx_byte(b), .tx(tx), .active(act), .done(done));
  uart_rx #(.CLKS(8)) r (.clk(clk), .rst_n(rst_n), .rx(tx), .dv(rv), .data(rd));
  initial clk = 0; always #5 clk = ~clk;
  task send(input [7:0] d); begin @(posedge clk); b <= d; dv <= 1; @(posedge clk); dv <= 0; wait (done); @(posedge clk); wait (!done); -> sent; end endtask
  always @(posedge clk) if (rv) begin if (rd !== exp[got[7:0]]) begin errors = errors + 1; $display("%0t: byte %0d is %h, expected %h", $time, got, rd, exp[got[7:0]]); end got = got + 1; sum = {sum[30:0], sum[31]} ^ {24'd0, rd}; end
  always @(sent) sum = sum + 1;
  initial begin
    if (!$value$plusargs("n=%d", n)) n = 1000; $readmemh("vec.hex", vec);
    for (i = 0; i < 256; i = i + 1) exp[i] = vec[i];
    rst_n = 0; dv = 0; b = 0; errors = 0; got = 0; sum = 0; repeat (4) @(negedge clk); rst_n = 1;
    fork begin : drive for (i = 0; i < n / 100 + 1; i = i + 1) send(vec[i & 255]); end
         begin : watch repeat (n / 100 + 1) @(sent); end join
    repeat (20) @(posedge clk); if (errors == 0 && got == n / 100 + 1) $display("PASS"); else $display("FAIL %0d errors, %0d bytes", errors, got);
    $display("%h", sum); $finish;
  end
endmodule
module uart_tx #(parameter CLKS = 8) (input clk, input rst_n, input tx_dv, input [7:0] tx_byte, output reg tx, output reg active, output reg done);
  localparam IDLE = 3'd0, START = 3'd1, DATA = 3'd2, STOP = 3'd3, CLEAN = 3'd4;
  reg [2:0] st; reg [7:0] cnt; reg [2:0] bitn; reg [7:0] data;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin st <= IDLE; cnt <= 0; bitn <= 0; tx <= 1; active <= 0; done <= 0; data <= 0; end
    else case (st)
      IDLE: begin tx <= 1; done <= 0; cnt <= 0; bitn <= 0; if (tx_dv) begin active <= 1; data <= tx_byte; st <= START; end end
      START: begin tx <= 0; if (cnt < CLKS-1) cnt <= cnt + 1; else begin cnt <= 0; st <= DATA; end end
      DATA: begin tx <= data[bitn];
        if (cnt < CLKS-1) cnt <= cnt + 1;
        else begin cnt <= 0; if (bitn < 7) bitn <= bitn + 1; else begin bitn <= 0; st <= STOP; end end end
      STOP: begin tx <= 1; if (cnt < CLKS-1) cnt <= cnt + 1; else begin done <= 1; cnt <= 0; st <= CLEAN; active <= 0; end end
      CLEAN: begin done <= 1; st <= IDLE; end
      default: st <= IDLE;
    endcase
endmodule
module uart_rx #(parameter CLKS = 8) (input clk, input rst_n, input rx, output reg dv, output reg [7:0] data);
  localparam IDLE = 0, START = 1, DATA = 2, STOP = 3, CLEAN = 4;
  reg [2:0] st; reg [7:0] cnt; reg [2:0] bitn; reg r1, r2;
  always @(posedge clk) begin r1 <= rx; r2 <= r1; end
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin st <= IDLE; cnt <= 0; bitn <= 0; dv <= 0; data <= 0; end
    else case (st)
      IDLE: begin dv <= 0; cnt <= 0; bitn <= 0; if (r2 == 1'b0) st <= START; end
      START: if (cnt == (CLKS-1)/2) begin if (r2 == 0) begin cnt <= 0; st <= DATA; end else st <= IDLE; end else cnt <= cnt + 1;
      DATA: if (cnt < CLKS-1) cnt <= cnt + 1; else begin cnt <= 0; data[bitn] <= r2; if (bitn < 7) bitn <= bitn + 1; else begin bitn <= 0; st <= STOP; end end
      STOP: if (cnt < CLKS-1) cnt <= cnt + 1; else begin dv <= 1; cnt <= 0; st <= CLEAN; end
      CLEAN: begin st <= IDLE; dv <= 0; end
      default: st <= IDLE;
    endcase
endmodule
