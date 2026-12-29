// a front panel, mostly idle: a prescaler's enable, debounced buttons, an encoder, PWM lamps, a seven-segment multiplexer, a watchdog
module tick_gen #(parameter N = 1000) (input clk, input rst, output reg tick);
  reg [$clog2(N)-1:0] c;
  always @(posedge clk) if (rst) begin c <= 0; tick <= 0; end else begin tick <= c == N - 1; c <= c == N - 1 ? 0 : c + 1; end
endmodule

module debounce #(parameter N = 4) (input clk, input rst, input ce, input pin, output reg state, output reg down, output reg up);
  reg [1:0] sync;  reg [$clog2(N+1)-1:0] c;
  always @(posedge clk) sync <= {sync[0], pin};
  always @(posedge clk)
    if (rst) begin c <= 0; state <= 0; down <= 0; up <= 0; end
    else begin
      down <= 0; up <= 0;
      if (ce) begin
        if (sync[1] == state) c <= 0;
        else if (c == N) begin state <= sync[1]; down <= sync[1]; up <= ~sync[1]; c <= 0; end
        else c <= c + 1;
      end
    end
endmodule

module pwm #(parameter W = 8) (input clk, input rst, input ce, input [W-1:0] duty, output reg out);
  reg [W-1:0] c;
  always @(posedge clk) if (rst) begin c <= 0; out <= 0; end else if (ce) begin c <= c + 1; out <= c < duty; end
endmodule

module seg7 (input [3:0] d, output reg [6:0] s);
  always @(d) case (d)
    4'h0: s = 7'h3F; 4'h1: s = 7'h06; 4'h2: s = 7'h5B; 4'h3: s = 7'h4F; 4'h4: s = 7'h66; 4'h5: s = 7'h6D; 4'h6: s = 7'h7D; 4'h7: s = 7'h07;
    4'h8: s = 7'h7F; 4'h9: s = 7'h6F; 4'hA: s = 7'h77; 4'hB: s = 7'h7C; 4'hC: s = 7'h39; 4'hD: s = 7'h5E; 4'hE: s = 7'h79; 4'hF: s = 7'h71;
  endcase
endmodule

module display (input clk, input rst, input ce, input [31:0] value, output reg [7:0] anode, output [6:0] seg);
  reg [2:0] digit;  wire [3:0] nibble = value[4*digit +: 4];
  seg7 u (nibble, seg);
  always @(posedge clk) if (rst) begin digit <= 0; anode <= 8'hFE; end else if (ce) begin digit <= digit + 1; anode <= {anode[6:0], anode[7]}; end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  wire ms;  tick_gen #(50) u_ms (clk, rst, ms);
  reg [23:0] t;  reg [7:0] pins;  integer i;
  always @(posedge clk) if (rst) begin t <= 0; pins <= 0; end else if (ms) begin t <= t + 1; for (i = 0; i < 8; i = i + 1) pins[i] <= t[4+i] ^ (t[3:0] < i ? t[0] : 1'b0); end   // they bounce
  wire [7:0] st, dn, up;  wire [7:0] lamp;  reg [31:0] value;  wire [7:0] an;  wire [6:0] sg;  reg [15:0] wd;  reg wd_rst;
  genvar g;
  generate for (g = 0; g < 8; g = g + 1) begin : b
    debounce #(4) u_d (.clk(clk), .rst(rst), .ce(ms), .pin(pins[g]), .state(st[g]), .down(dn[g]), .up(up[g]));
    pwm #(8) u_p (.clk(clk), .rst(rst), .ce(ms), .duty(value[4*g +: 4] * 8'd16), .out(lamp[g]));
  end endgenerate
  display u_disp (.clk(clk), .rst(rst), .ce(ms), .value(value), .anode(an), .seg(sg));
  always @(posedge clk)
    if (rst) begin value <= 0; wd <= 16'hFFFF; wd_rst <= 0; end
    else begin
      wd <= |dn ? 16'hFFFF : wd - 1;
      wd_rst <= wd == 0;
      if (dn[0]) value <= value + 1;
      if (dn[1]) value <= value - 1;
      if (dn[2]) value <= {value[27:0], value[31:28]};
      if (up[3]) value <= value ^ 32'h00FF00FF;
      if (dn[4]) value <= value + 32'h01010101;
      if (wd_rst) value <= 0;
    end
  assign q = {an, lamp, 1'b0, sg, st};
endmodule
