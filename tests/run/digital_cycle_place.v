//@ args: --run
// A component that leaves its kernel in the middle of a time step, its cycle still to come. What that would have written with `<=` (`d`, a
// clock that the design divides itself) has the place of the cycle in the queue: ahead of `en <= ...`, which a later process wrote. So the
// block that `d` wakes reads the first `b` of the step, and the bench, which the fall of `en` wakes, writes the second one after it.
module dut(input clk, input rst, input [7:0] b, output [31:0] q, output reg [7:0] p);
  reg [31:0] s, u;
  reg [3:0] c;
  reg d;
  initial d = 0;
  always @(posedge clk) d <= ~d;
  always @(posedge clk)
    if (rst) begin s <= 1099338304; c <= 0; end else begin c <= c + 1; if (b[0]) s <= s + u + 1; end
  always @(posedge d) if (rst) u <= 5; else u <= {u, 1'b0} + b;
  assign q = s + {28'd0, c};
endmodule
module digital_cycle_place;
  reg clk, rst, en;
  reg [31:0] a, sum;
  reg [7:0] b;
  integer seed, n;
  wire [31:0] q;
  wire [7:0] p;
  dut u(.clk(clk), .rst(rst), .b(b), .q(q), .p(p));
  initial $dumpfile("digital_cycle_place.vcd");  // (nothing is dumped; without this line the component stays)
  always #5 clk = ~clk;
  initial begin
    clk = 0; rst = 1;
    repeat (3) @(negedge clk);
    rst = 0;
    repeat (80) begin @(posedge clk or negedge en); b = $random(seed); a = $random & 32'hff; end
    #6 $display("end %0t %h", $time, q);
    $finish(0);
  end
  always @(negedge clk) a <= (q && {rst, rst}) + (q && n);
  always @(posedge en or posedge clk) begin if (q !== 32'bx) sum = sum ^ {p, q[23:0]}; en = $random; end
  always @(posedge clk) en <= (rst & 1'd1) * (q && q);
endmodule
