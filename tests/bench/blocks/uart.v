// UART transmitter and receiver, one-process state machines, loop back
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
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  wire rst_n = ~rst; reg [7:0] b; reg [31:0] sum; wire tx, act, done, dv; wire [7:0] rx;
  uart_tx #(.CLKS(8)) t (.clk(clk), .rst_n(rst_n), .tx_dv(!act && !done), .tx_byte(b), .tx(tx), .active(act), .done(done));
  uart_rx #(.CLKS(8)) r (.clk(clk), .rst_n(rst_n), .rx(tx), .dv(dv), .data(rx));
  always @(posedge clk or negedge rst_n) if (!rst_n) begin b <= 8'h5a; sum <= 0; end else begin if (done) b <= {b[6:0], b[7]^b[5]^b[4]^b[3]}; if (dv) sum <= {sum[23:0], sum[31:24]} + rx; end
  assign q = sum ^ {31'd0, tx};
endmodule
