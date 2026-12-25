//@ args: --run --std=1364-2005 -w
// The primitives of cell libraries (clause 8): flip-flops with and without reset and set, a scan
// multiplexer, a latch and a notifier, stepped through every change of every input.
primitive p_mux(output y, input a, b, s);
  table 1 ? 0 : 1; 0 ? 0 : 0; ? 1 1 : 1; ? 0 1 : 0; 0 0 x : 0; 1 1 x : 1; endtable
endprimitive
primitive p_dff(output reg q, input d, c, n);
  table
    0 (01) ? : ? : 0; 1 (01) ? : ? : 1;
    0 (x1) ? : 0 : 0; 1 (x1) ? : 1 : 1; 0 (0x) ? : 0 : 0; 1 (0x) ? : 1 : 1;
    ? (?0) ? : ? : -; ? (1x) ? : ? : -; * ? ? : ? : -; ? ? * : ? : x;
  endtable
endprimitive
primitive p_dffrs(output reg q, input d, c, r, s);
  initial q = 1'b0;
  table
    ? ? 1 ? : ? : 0; ? ? 0 1 : ? : 1; 0 r 0 0 : ? : 0; 1 r 0 0 : ? : 1; 0 r x 0 : ? : 0; 1 r 0 x : ? : 1;
    ? n 0 0 : ? : -; * ? 0 0 : ? : -; ? ? (?0) 0 : ? : -; ? ? 0 (?0) : ? : -; ? ? x 0 : 0 : 0;
  endtable
endprimitive
primitive p_latch(output reg q, input d, g);
  table 0 1 : ? : 0; 1 1 : ? : 1; ? 0 : ? : -; 0 x : 0 : 0; 1 x : 1 : 1; endtable
endprimitive
module cells(input d, c, r, s, output [4:0] q);
  reg n;
  wire m;
  p_mux  u0(m, d, q[1], s);
  p_dff  u1(q[0], m, c, n);
  p_dffrs u2(q[1], d, c, r, s);
  p_latch u3(q[2], d, c);
  p_dff  u4(q[3], q[0], c, n);       // a chain on one clock
  buf (cb, c);
  p_dffrs u5(q[4], d, cb, r, 1'b0);
endmodule
module tb;
  reg d = 0, c = 0, r = 0, s = 0;
  wire [4:0] q;
  cells u(d, c, r, s, q);
  reg clk = 0;
  reg [15:0] l = 1;
  wire [4:0] o;
  reg [31:0] sum = 0;
  cells v(l[0], clk, l[15:12] == 0, l[11:9] == 3'b101 && l[15:12] != 0, o);
  always #5 clk = ~clk;
  always @(posedge clk) l <= {l[14:0], l[15] ^ l[13] ^ l[12] ^ l[10]};
  always @(negedge clk) sum <= {sum[30:0], sum[31]} ^ o;   // (at the other edge they change)
  function val(input [1:0] k); val = k == 0 ? 1'b0 : k == 1 ? 1'b1 : 1'bx; endfunction
  integer i, j, k;
  reg [8*9-1:0] line;
  initial begin
    #1;
    // From each of the 81 states of the inputs, each input to each other value and back.
    for (i = 0; i < 81; i = i + 1)
      for (j = 0; j < 4; j = j + 1)
        for (k = 0; k < 3; k = k + 1) begin
          #1 s = val(i / 27); #1 r = val(i / 9 % 3); #1 d = val(i % 3); #1 c = val(i / 3 % 3);
          #1 case (j) 0: d = val(k); 1: c = val(k); 2: r = val(k); default: s = val(k); endcase
          #1 $write("%b%s", q, k == 2 ? (j == 3 ? "\n" : "  ") : " ");
        end
    #9000 $display("%h %b", sum, o);
    u.n = 0; #1 $display("notifier %b", q);
    $finish;
  end
endmodule
