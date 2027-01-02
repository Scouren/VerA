//@ args: --run
// A clocked block that writes one variable with `=` and the others with `<= #2`. In a value change dump the first changes at the clock edge and
// the others 2 ns later, also where nobody else reads the first.
module dut(input c0, input [7:0] en, output reg [7:0] r19, output reg [7:0] r20);
  reg [63:0] r15 = 243; reg [31:0] v21;
  initial begin r19 = 1; r20 = 2; end
  always @(negedge c0) begin
    v21 = (r15 * 8'hea) >>> en[2:0];
    if (r15[50:39]) r19 <= #2 r20; else r20 <= #2 r19 + en;
  end
endmodule
module top;
  reg c0; reg [7:0] en; wire [7:0] a, b; integer k, seed, fd, lines; reg [8*100:1] text;
  dut u0(c0, en, a, b);
  initial begin $dumpfile("digital_dump_beside_delay.vcd"); $dumpvars(0, u0); end
  initial begin #5 c0 = 0; repeat (20) #10 c0 = ~c0; end
  initial begin
    seed = 1;
    for (k = 0; k < 24; k = k + 1) begin en = $random(seed); #7; end
    $dumpflush; fd = $fopen("digital_dump_beside_delay.vcd", "r"); lines = 0;
    while ($fgets(text, fd)) begin lines = lines + 1; if (lines > 2) $write("%0s", text); end
    $finish;
  end
endmodule
