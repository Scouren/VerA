//@ args: --run --std=1364-2005
// Two clocked processes write one memory: with one clock, with two clocks in phase, half a
// period apart and in the ratio 5:7. Where both write one word at one time the process that
// comes later in the text has the last word.
module ports #(parameter W = 16) (input ca, cb, input wea, web, input [1:0] ba, input [3:0] aa, ab, input [W-1:0] da, db,
                                  output reg [W-1:0] qa, qb);
  reg [W-1:0] ram[0:15];
  integer i;
  initial for (i = 0; i < 16; i = i + 1) ram[i] = i * 257;
  always @(posedge ca) begin
    qa <= ram[aa];
    if (wea && ba[0]) ram[aa][7:0] <= da[7:0];
    if (wea && ba[1]) ram[aa][15:8] <= da[15:8];
  end
  always @(posedge cb) begin
    if (web) ram[ab] <= db;
    qb <= ram[ab];
  end
endmodule
module drive(input c, input [31:0] seed, output reg we, output reg [1:0] b, output reg [3:0] a, output reg [15:0] d);
  reg [31:0] r;
  initial begin r = seed; we = 0; b = 0; a = 0; d = 0; end
  always @(negedge c) begin
    r <= {r[30:0], r[31] ^ r[21] ^ r[1] ^ r[0]} + 32'h9e37;
    we <= r[3]; b <= r[5:4]; a <= {2'b0, r[8:7]}; d <= r[27:12];
  end
endmodule
module pair(input ca, cb, input stop);
  wire wa, wb;
  wire [1:0] ba, bb;
  wire [3:0] aa, ab;
  wire [15:0] da, db, qa, qb;
  reg [31:0] sum = 0;
  drive u(ca, 32'h12345678, wa, ba, aa, da), v(cb, 32'h9abcdef1, wb, bb, ab, db);
  ports p(ca, cb, wa, wb, ba, aa, ab, da, db, qa, qb);
  always @(negedge ca) sum <= {sum[30:0], sum[31]} ^ {qa, qb};
  always @(posedge stop) $display("%m %h ram %h %h %h %h", sum, p.ram[0], p.ram[1], p.ram[2], p.ram[3]);
endmodule
module over(input a, input b, input [3:0] x, output reg [7:0] q);   // the second clock writes over a word: at the next edge of the first the same value is written anew
  reg [7:0] m [0:3];
  always @(posedge a) if (x[0]) m[x[1]] <= {4'd5, x};
  always @(posedge b) m[0] <= 1;
  always @(negedge a) q <= m[0];
endmodule
module writes;
  reg a = 0, b = 0;
  reg [3:0] x = 1;
  wire [7:0] q;
  over o(a, b, x, q);
  initial begin repeat (9) begin #3 a = 1; #3 a = 0; #1 b = 1; #2 b = 0; if ($time == 45) x = 0; end $display("over %h", q); end
  always @(posedge b) if ($time > 8 && $time < 60) $display("over %h at %0t", q, $time);
endmodule
module tb;
  reg c = 0, d = 0, e = 0, f = 0, stop = 0;
  always #35 c = ~c;
  initial #17 forever #35 d = ~d;
  always #25 e = ~e;
  always #35 f = ~f;
  pair same(c, c, stop), phase(c, f, stop), apart(c, d, stop), ratio(e, c, stop);
  // By hand: both ports of `same` write word 9 at one edge.
  reg k = 0, w = 0;
  reg [15:0] x = 16'h1111, y = 16'h2222;
  wire [15:0] ox, oy;
  ports one(k, k, w, w, 2'b11, 4'd9, 4'd9, x, y, ox, oy);
  initial begin
    #1 w = 1; #1 k = 1; #1 $display("word %h, read %h %h", one.ram[9], ox, oy);
    k = 0; #1 w = 0; k = 1; #1 $display("word %h, read %h %h", one.ram[9], ox, oy);
    #100000 stop = 1;
    #1 $finish;
  end
endmodule
