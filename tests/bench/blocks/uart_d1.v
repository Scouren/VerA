// UART transmitter and receiver, one-process state machines, loop back
module uart_tx #(parameter CLKS = 8) (input clk, input rst_n, input tx_dv, input [7:0] tx_byte, output reg tx, output reg active, output reg done);
  localparam IDLE = 3'd0, START = 3'd1, DATA = 3'd2, STOP = 3'd3, CLEAN = 3'd4;
  reg [2:0] st; reg [7:0] cnt; reg [2:0] bitn; reg [7:0] data;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin st <= #1 IDLE; cnt <= #1 0; bitn <= #1 0; tx <= #1 1; active <= #1 0; done <= #1 0; data <= #1 0; end
    else case (st)
      IDLE: begin tx <= #1 1; done <= #1 0; cnt <= #1 0; bitn <= #1 0; if (tx_dv) begin active <= #1 1; data <= #1 tx_byte; st <= #1 START; end end
      START: begin tx <= #1 0; if (cnt < CLKS-1) cnt <= #1 cnt + 1; else begin cnt <= #1 0; st <= #1 DATA; end end
      DATA: begin tx <= #1 data[bitn];
        if (cnt < CLKS-1) cnt <= #1 cnt + 1;
        else begin cnt <= #1 0; if (bitn < 7) bitn <= #1 bitn + 1; else begin bitn <= #1 0; st <= #1 STOP; end end end
      STOP: begin tx <= #1 1; if (cnt < CLKS-1) cnt <= #1 cnt + 1; else begin done <= #1 1; cnt <= #1 0; st <= #1 CLEAN; active <= #1 0; end end
      CLEAN: begin done <= #1 1; st <= #1 IDLE; end
      default: st <= #1 IDLE;
    endcase
endmodule
module uart_rx #(parameter CLKS = 8) (input clk, input rst_n, input rx, output reg dv, output reg [7:0] data);
  localparam IDLE = 0, START = 1, DATA = 2, STOP = 3, CLEAN = 4;
  reg [2:0] st; reg [7:0] cnt; reg [2:0] bitn; reg r1, r2;
  always @(posedge clk) begin r1 <= #1 rx; r2 <= #1 r1; end
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin st <= #1 IDLE; cnt <= #1 0; bitn <= #1 0; dv <= #1 0; data <= #1 0; end
    else case (st)
      IDLE: begin dv <= #1 0; cnt <= #1 0; bitn <= #1 0; if (r2 == 1'b0) st <= #1 START; end
      START: if (cnt == (CLKS-1)/2) begin if (r2 == 0) begin cnt <= #1 0; st <= #1 DATA; end else st <= #1 IDLE; end else cnt <= #1 cnt + 1;
      DATA: if (cnt < CLKS-1) cnt <= #1 cnt + 1; else begin cnt <= #1 0; data[bitn] <= #1 r2; if (bitn < 7) bitn <= #1 bitn + 1; else begin bitn <= #1 0; st <= #1 STOP; end end
      STOP: if (cnt < CLKS-1) cnt <= #1 cnt + 1; else begin dv <= #1 1; cnt <= #1 0; st <= #1 CLEAN; end
      CLEAN: begin st <= #1 IDLE; dv <= #1 0; end
      default: st <= #1 IDLE;
    endcase
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  wire rst_n = ~rst; reg [7:0] b; reg [31:0] sum; wire tx, act, done, dv; wire [7:0] rx;
  uart_tx #(.CLKS(8)) t (.clk(clk), .rst_n(rst_n), .tx_dv(!act && !done), .tx_byte(b), .tx(tx), .active(act), .done(done));
  uart_rx #(.CLKS(8)) r (.clk(clk), .rst_n(rst_n), .rx(tx), .dv(dv), .data(rx));
  always @(posedge clk or negedge rst_n) if (!rst_n) begin b <= #1 8'h5a; sum <= #1 0; end else begin if (done) b <= #1 {b[6:0], b[7]^b[5]^b[4]^b[3]}; if (dv) sum <= #1 {sum[23:0], sum[31:24]} + rx; end
  assign q = sum ^ {31'd0, tx};
endmodule
