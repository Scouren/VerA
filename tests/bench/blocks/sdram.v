// SDRAM controller: command state machine, refresh, a bidirectional data bus, and a behavioural memory with four banks
module sdram_ctl (input clk, input rst_n, input req, input we, input [15:0] addr, input [15:0] wd, output reg [15:0] rd, output reg ack, output reg [3:0] cmd, output reg [1:0] ba, output reg [11:0] a, inout [15:0] dq);
  localparam NOP=4'b0111, ACT=4'b0011, RDC=4'b0101, WRC=4'b0100, PRE=4'b0010, REF=4'b0001;
  localparam S_IDLE=0, S_ACT=1, S_RCD=2, S_RW=3, S_CL=4, S_DATA=5, S_PRE=6, S_REF=7;
  reg [2:0] st; reg [3:0] t; reg [8:0] rc; reg oe; reg [15:0] dout; wire ref_due = rc >= 9'd390;
  assign dq = oe ? dout : 16'hzzzz;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin st <= S_IDLE; t <= 0; rc <= 0; oe <= 0; dout <= 0; cmd <= NOP; ba <= 0; a <= 0; ack <= 0; rd <= 0; end
    else begin
      rc <= rc + 1; cmd <= NOP; ack <= 0; oe <= 0;
      case (st)
        S_IDLE: if (ref_due) begin cmd <= REF; rc <= 0; t <= 6; st <= S_REF; end else if (req && !ack) begin cmd <= ACT; ba <= addr[15:14]; a <= {4'd0, addr[13:6]}; st <= S_ACT; end
        S_ACT: st <= S_RCD;
        S_RCD: begin cmd <= we ? WRC : RDC; a <= {6'd0, addr[5:0]}; oe <= we; dout <= wd; t <= 2; st <= we ? S_PRE : S_CL; end
        S_CL: begin t <= t - 1; if (t == 1) st <= S_DATA; end
        S_DATA: begin rd <= dq; t <= 2; st <= S_PRE; end
        S_PRE: begin if (t == 2) begin cmd <= PRE; a[10] <= 1; end t <= t - 1; if (t == 1) begin ack <= 1; st <= S_IDLE; end end
        S_REF: begin t <= t - 1; if (t == 0) st <= S_IDLE; end
        default: st <= S_IDLE;
      endcase
    end
endmodule
module sdram_model (input clk, input [3:0] cmd, input [1:0] ba, input [11:0] a, inout [15:0] dq);
  reg [15:0] bank0 [0:16383], bank1 [0:16383], bank2 [0:16383], bank3 [0:16383];
  reg [7:0] row [0:3]; reg [15:0] p1, p2; reg o1, o2; integer i;
  initial begin for (i = 0; i < 16384; i = i + 1) begin bank0[i] = i; bank1[i] = i * 3; bank2[i] = i * 5; bank3[i] = i * 7; end for (i = 0; i < 4; i = i + 1) row[i] = 0; p1 = 0; p2 = 0; o1 = 0; o2 = 0; end
  assign dq = o2 ? p2 : 16'bz;
  wire [13:0] at = {row[ba], a[5:0]};
  always @(posedge clk) begin
    o1 <= 0; o2 <= o1; p2 <= p1;
    case (cmd)
      4'b0011: row[ba] <= a[7:0];
      4'b0101: begin o1 <= 1; case (ba) 2'd0: p1 <= bank0[at]; 2'd1: p1 <= bank1[at]; 2'd2: p1 <= bank2[at]; 2'd3: p1 <= bank3[at]; endcase end
      4'b0100: case (ba) 2'd0: bank0[at] <= dq; 2'd1: bank1[at] <= dq; 2'd2: bank2[at] <= dq; 2'd3: bank3[at] <= dq; endcase
      default: ;
    endcase
  end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] l, sum; wire ack; wire [15:0] rd; wire [3:0] cmd; wire [1:0] ba; wire [11:0] a; wire [15:0] dq; wire rst_n = ~rst;
  sdram_ctl c (.clk(clk), .rst_n(rst_n), .req(1'b1), .we(l[31]), .addr(l[15:0] & 16'hc7ff), .wd(l[30:15]), .rd(rd), .ack(ack), .cmd(cmd), .ba(ba), .a(a), .dq(dq));
  sdram_model m (.clk(clk), .cmd(cmd), .ba(ba), .a(a), .dq(dq));
  always @(posedge clk or negedge rst_n) if (!rst_n) begin l <= 32'h77; sum <= 0; end else if (ack) begin l <= {l[30:0], l[31]^l[21]^l[1]^l[0]}; sum <= {sum[30:0], sum[31]} + {16'd0, rd}; end
  assign q = sum;
endmodule
