//@ args: --run --std=1364-2005
// `<=` in an `always @*`: the value the logic settles at is the one `=` gives, unless somebody
// can look before the update (11.3: the nonblocking update comes after the active events).
module tb;
  reg clk = 0;
  reg [1:0] s = 0;
  reg [7:0] a = 1, b = 2, acc = 0;
  reg [7:0] y, z, early;
  reg carry, go = 0;
  wire [7:0] sum = y + z;
  always #5 clk = ~clk;
  always @* case (s) 0: y <= a; 1: y <= b; 2: y <= a ^ b; default: y <= 8'hff; endcase
  always @* begin z <= y >> 1; carry <= y[0]; end           // logic after logic
  always @(posedge clk) begin go <= 1; if (go) acc <= acc + sum + carry; s <= s + 1; a <= a + 3; b <= {b[6:0], b[7]}; end
  // Somebody looks at `m` before the update.
  reg t = 0;
  reg m;
  always @(t) m <= t;
  initial begin
    #2 t = 1; $display("now %b", m); #0 $display("#0 %b", m); #1 $display("later %b", m);
    repeat (6) @(negedge clk) $display("%0d %0d %0d %b %0d", y, z, sum, carry, acc);
    #4000 $display("%0d %0d %0d %b %0d", y, z, sum, carry, acc);
    $finish;
  end
endmodule
