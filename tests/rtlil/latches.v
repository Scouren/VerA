//@ args: --emit=rtlil
// cosim: clean
// What a process without a clock leaves unassigned on some path is a latch ($dlatch), bit by
// bit; a variable that nothing else reads is not written at all.
module latches(input en, input [1:0] s, input [3:0] d, output reg [3:0] q, part, out, output reg [1:0] two);
  reg [3:0] tmp;
  initial begin q = 0; part = 0; two = 1; end
  always @* if (en) q = d;
  always @(en or d) begin
    part[1:0] = d[1:0];              // always assigned
    if (en) part[3:2] = d[3:2];
  end
  always @*
    case (s)
      2'd0: two = 1;
      2'd1: two = 2;
      2'd3: two = 0;
    endcase
  always @* begin
    if (en) begin
      tmp = d + 1;
      out = tmp;
    end else out = 0;
  end
endmodule
