// an accumulator machine of 8 bits, microcoded by a state machine in one big block with tasks, as old cores are; memory-mapped timer
module cpu8 (input clk, input rst, output reg [15:0] ab, input [7:0] di, output reg [7:0] dout, output reg wr, input irq, output [7:0] acc);
  reg [7:0] a, x, y, sp, op, lo;  reg [15:0] pc;  reg c, z, n, v, id;  reg [3:0] st;
  parameter FETCH = 0, DECODE = 1, OPER = 2, ABSH = 3, MEMR = 4, MEMW = 5, PUSH = 6, PULL = 7, JSR1 = 8, JSR2 = 9, RTS1 = 10, RTS2 = 11, RTS3 = 12, WAITM = 13;
  assign acc = a;
  task flags(input [7:0] r); begin z = r == 8'd0; n = r[7]; end endtask
  task alu(input [2:0] f, input [7:0] m);
    reg [8:0] t;
    begin
      case (f)
        3'd0: a = a | m;
        3'd1: a = a & m;
        3'd2: a = a ^ m;
        3'd3: begin t = {1'b0, a} + {1'b0, m} + {8'd0, c}; v = (a[7] == m[7]) && (t[7] != a[7]); c = t[8]; a = t[7:0]; end
        3'd7: begin t = {1'b0, a} - {1'b0, m} - {8'd0, ~c}; v = (a[7] != m[7]) && (t[7] != a[7]); c = ~t[8]; a = t[7:0]; end
        3'd5: a = m;
        3'd6: begin t = {1'b0, a} - {1'b0, m}; c = ~t[8]; flags(t[7:0]); end
        default: ;
      endcase
      if (f != 3'd6) flags(a);
    end
  endtask
  task next(input [15:0] at); begin pc = at; ab <= at; st = FETCH; end endtask
  reg taken;
  always @(posedge clk)
    if (rst) begin a = 0; x = 0; y = 0; sp = 8'hFF; c = 0; z = 0; n = 0; v = 0; id = 1; wr <= 0; dout <= 0; op = 0; lo = 0; next(16'h0200); end
    else begin
      wr <= 1'b0;
      case (st)
        FETCH: begin op = di; pc = pc + 1; ab <= pc; st = DECODE; end
        DECODE: casez (op)
          8'b???_010_01: begin alu(op[7:5], di); next(pc + 16'd1); end                       // immediate
          8'b???_011_01, 8'b1010_1110: begin lo = di; pc = pc + 1; ab <= pc; st = ABSH; end   // absolute
          8'b???_100_00: begin                                                               // branches
            case (op[7:6]) 2'd0: taken = n; 2'd1: taken = v; 2'd2: taken = c; 2'd3: taken = z; endcase
            if (taken == op[5]) next(pc + 16'd1 + {{8{di[7]}}, di}); else next(pc + 16'd1);
          end
          8'h4C, 8'h20: begin lo = di; pc = pc + 1; ab <= pc; st = op == 8'h4C ? ABSH : JSR1; end
          8'h60: begin sp = sp + 1; ab <= {8'h01, sp}; st = RTS1; end
          8'hA2: begin x = di; flags(x); next(pc + 16'd1); end
          8'hA0: begin y = di; flags(y); next(pc + 16'd1); end
          8'hE8: begin x = x + 1; flags(x); st = FETCH; end
          8'hCA: begin x = x - 1; flags(x); st = FETCH; end
          8'hC8: begin y = y + 1; flags(y); st = FETCH; end
          8'h8A: begin a = x; flags(a); st = FETCH; end
          8'h98: begin a = y; flags(a); st = FETCH; end
          8'hAA: begin x = a; flags(x); st = FETCH; end
          8'h0A: begin {c, a} = {a, 1'b0}; flags(a); st = FETCH; end
          8'h4A: begin {a, c} = {1'b0, a}; flags(a); st = FETCH; end
          8'h2A: begin {c, a} = {a, c}; flags(a); st = FETCH; end
          8'h18: begin c = 0; st = FETCH; end
          8'h38: begin c = 1; st = FETCH; end
          8'h48: begin ab <= {8'h01, sp}; dout <= a; wr <= 1; sp = sp - 1; st = PUSH; end
          8'h68: begin sp = sp + 1; ab <= {8'h01, sp}; st = PULL; end
          default: st = FETCH;
        endcase
        ABSH: begin
          pc = pc + 1;
          if (op == 8'h4C) next({di, lo});
          else if (op[7:5] == 3'b100) begin ab <= {di, lo} + {8'd0, x}; dout <= a; wr <= 1'b1; st = MEMW; end
          else begin ab <= {di, lo} + (op[1:0] == 2'b01 ? {8'd0, x} : 16'd0); st = MEMR; end
        end
        MEMR: begin if (op[1:0] == 2'b10) begin x = di; flags(x); end else alu(op[7:5], di); next(pc); end
        MEMW, PUSH: next(pc);
        PULL: begin a = di; flags(a); next(pc); end
        JSR1: begin y = di; ab <= {8'h01, sp}; dout <= pc[15:8]; wr <= 1; sp = sp - 1; st = JSR2; end
        JSR2: begin ab <= {8'h01, sp}; dout <= pc[7:0]; wr <= 1; sp = sp - 1; pc = {y, lo}; st = PUSH; end
        RTS1: begin lo = di; sp = sp + 1; ab <= {8'h01, sp}; st = RTS2; end
        RTS2: next({di, lo} + 16'd1);
        default: next(pc);
      endcase
    end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [7:0] ram [0:4095];  wire [15:0] ab;  wire [7:0] dq, acc;  wire wr;  reg [7:0] tim;  reg [31:0] sum;  integer i;
  wire [7:0] di = ab[15:12] == 4'hF ? tim : ram[ab[11:0]];
  cpu8 u (.clk(clk), .rst(rst), .ab(ab), .di(di), .dout(dq), .wr(wr), .irq(1'b0), .acc(acc));
  always @(posedge clk) begin if (wr) ram[ab[11:0]] <= dq; if (rst) tim <= 0; else tim <= tim + 1; end
  always @(posedge clk) if (rst) sum <= 0; else if (wr) sum <= {sum[26:0], sum[31:27]} ^ {ab, 8'd0, dq};
  initial begin
    for (i = 0; i < 4096; i = i + 1) ram[i] = i * 13 + (i >> 4);
    // 0200: LDX #0; loop: LDA 0400,X; ADC 0500,X; EOR F000; STA 0400,X; ASL; JSR 0230; INX; BNE loop; JMP 0200
    {ram[512], ram[513], ram[514], ram[515], ram[516], ram[517], ram[518], ram[519]} = 64'hA2_00_BD_00_04_7D_00_05;
    ram[514] = 8'hAD; ram[517] = 8'h6D;
    {ram[520], ram[521], ram[522], ram[523], ram[524], ram[525], ram[526], ram[527]} = 64'h49_5A_8D_00_04_0A_20_30;
    {ram[528], ram[529], ram[530], ram[531], ram[532], ram[533], ram[534], ram[535]} = 64'h02_E8_D0_EE_4C_00_02_EA;
    // 0230: PHA; TXA; LDY #5; l: LSR; ROL; ADC #7; INY; BNE-ish; PLA; RTS
    {ram[560], ram[561], ram[562], ram[563], ram[564], ram[565], ram[566], ram[567]} = 64'h48_8A_A0_FB_4A_2A_69_07;
    {ram[568], ram[569], ram[570], ram[571], ram[572], ram[573], ram[574], ram[575]} = 64'hC8_D0_F9_68_60_EA_EA_EA;
  end
  assign q = sum ^ {acc, 8'd0, ab};
endmodule
