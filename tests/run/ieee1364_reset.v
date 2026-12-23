//@ args: --run --std=1364-2005
// IEEE 1364-2005 Annex C.7: $reset starts the simulation again; the count and the value outlive it.
module top;
  integer i;
  reg [3:0] r;
  wire [3:0] w;
  reg clk = 0;
  assign w = r;
  always #5 clk = ~clk;
  initial $monitor("%0t count %0d value %0d r %b w %b i %0d", $time, $reset_count, $reset_value, r, w, i);
  initial begin
    if ($reset_count == 0) begin
      #3 i = 41; r = 4'h5;
      force w = 4'h9;
      #4 $reset(1, i + 1, 1);
      $display("BAD: after the reset");
    end else if ($reset_count == 1) begin
      #2 r = $reset_value;
      #11 $reset(1, 7);
    end else begin
      #1 r = 0;
      #6 $display("ends at %0t clk %b", $time, clk);
      $reset;
    end
  end
endmodule
