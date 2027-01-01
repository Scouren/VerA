// I2C: open-drain pins with pull-ups, a master that writes and reads a byte, a slave with 16 registers
module i2c_master (input clk, input rst_n, input go, input rw, input [6:0] addr, input [7:0] reg_a, input [7:0] wd, output reg [7:0] rd, output reg busy, inout scl, inout sda);
  reg scl_oe, sda_oe; assign scl = scl_oe ? 1'b0 : 1'bz; assign sda = sda_oe ? 1'b0 : 1'bz;
  reg [2:0] st; reg [1:0] ph; reg [3:0] n; reg [7:0] sh; reg [1:0] byt; reg [1:0] c;
  localparam IDLE=0, START=1, BITS=2, ACK=3, STOP=4;
  wire tick = c == 3; wire rdph = rw && byt == 2;
  always @(posedge clk or negedge rst_n) if (!rst_n) c <= 0; else c <= c + 1;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin scl_oe <= 0; sda_oe <= 0; st <= IDLE; ph <= 0; n <= 0; sh <= 0; byt <= 0; busy <= 0; rd <= 0; end
    else if (tick) case (st)
      IDLE: if (go) begin st <= START; busy <= 1; ph <= 0; sh <= {addr, rw}; byt <= 0; end
      START: begin ph <= ph + 1; if (ph == 0) sda_oe <= 1; if (ph == 1) begin scl_oe <= 1; st <= BITS; n <= 0; ph <= 0; end end
      BITS: begin ph <= ph + 1;
        case (ph) 0: sda_oe <= rdph ? 1'b0 : ~sh[7]; 1: scl_oe <= 0; 2: begin if (rdph) rd <= {rd[6:0], sda}; sh <= {sh[6:0], 1'b0}; end
        3: begin scl_oe <= 1; n <= n + 1; if (n == 7) begin n <= 0; st <= ACK; end end endcase end
      ACK: begin ph <= ph + 1;
        case (ph) 0: sda_oe <= 0; 1: scl_oe <= 0; 3: begin scl_oe <= 1; byt <= byt + 1; sh <= byt == 0 ? reg_a : wd; st <= byt == 2 ? STOP : BITS; end endcase end
      STOP: begin ph <= ph + 1; case (ph) 0: sda_oe <= 1; 1: scl_oe <= 0; 2: sda_oe <= 0; 3: begin st <= IDLE; busy <= 0; end endcase end
    endcase
endmodule
module i2c_slave #(parameter ADDR = 7'h42) (input clk, input rst_n, inout scl, inout sda);
  reg oe; assign sda = oe ? 1'b0 : 1'bz;
  reg [2:0] ss, sd; reg [7:0] mem [0:15]; reg [7:0] sh; reg [3:0] n; reg [1:0] byt; reg on, rw, hit; reg [3:0] ra; integer i;
  wire rise = ss[2:1] == 2'b01, fall = ss[2:1] == 2'b10, start = ss[2] & ss[1] & sd[2] & ~sd[1], stop = ss[2] & ss[1] & ~sd[2] & sd[1];
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin ss <= 7; sd <= 7; oe <= 0; sh <= 0; n <= 0; byt <= 0; on <= 0; rw <= 0; hit <= 0; ra <= 0; for (i = 0; i < 16; i = i + 1) mem[i] <= i * 17; end
    else begin
      ss <= {ss[1:0], scl}; sd <= {sd[1:0], sda};
      if (start) begin on <= 1; n <= 0; byt <= 0; hit <= 0; oe <= 0; end
      else if (stop) begin on <= 0; oe <= 0; end
      else if (on && rise && n < 8) begin sh <= {sh[6:0], sd[1]}; n <= n + 1; end
      else if (on && rise && n == 8) n <= 9;
      else if (on && fall) begin
        if (n == 8) begin
          if (byt == 0) begin hit <= sh[7:1] == ADDR; rw <= sh[0]; oe <= sh[7:1] == ADDR; end
          else if (byt == 1) begin ra <= sh[3:0]; oe <= hit; end
          else begin if (hit && !rw) mem[ra] <= sh; oe <= hit & ~rw; end
        end else if (n == 9) begin n <= 0; byt <= byt + 1; oe <= (byt == 1 && rw && hit) ? ~mem[ra][7] : 0; end
        else if (byt == 2 && rw && hit) oe <= ~mem[ra][7-n[2:0]];
      end
    end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  wire scl, sda; pullup (scl); pullup (sda); wire rst_n = ~rst;
  reg [15:0] l; reg [31:0] sum; reg b1; wire busy; wire [7:0] rd;
  i2c_master m (.clk(clk), .rst_n(rst_n), .go(1'b1), .rw(l[4]), .addr(7'h42), .reg_a({4'd0, l[3:0]}), .wd(l[15:8]), .rd(rd), .busy(busy), .scl(scl), .sda(sda));
  i2c_slave s (.clk(clk), .rst_n(rst_n), .scl(scl), .sda(sda));
  always @(posedge clk or negedge rst_n) if (!rst_n) begin l <= 16'hace1; sum <= 0; b1 <= 0; end
    else begin b1 <= busy; if (b1 & ~busy) begin l <= {l[14:0], l[15]^l[13]^l[12]^l[10]}; sum <= {sum[26:0], sum[31:27]} + {24'd0, rd}; end end
  assign q = sum ^ {30'd0, scl, sda};
endmodule
