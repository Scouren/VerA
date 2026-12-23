//@ args: --emit=rtlil
// cosim: clean
// Attributes of the source go to the module, wires, memories, cells and registers.
(* use_dsp = "no", version = 3 *)
module attributes(input clk, (* pin = "A1" *) input [3:0] a, output [3:0] y, output reg [3:0] q = 0);
  (* keep *) wire [3:0] unused = a + 1;
  (* ram_style = "block" *) reg [3:0] mem [0:3];
  (* fsm_encoding = "one-hot", empty = "", quoted = "a\"b\\c" *) reg [3:0] state = 4'b0001;
  initial begin mem[0] = 1; mem[1] = 2; mem[2] = 3; mem[3] = 4; end
  (* keep_hierarchy, weight = 8'hf0 *) attributes_child u(a, y);
  (* async_reg = "true" *) always @(posedge clk) begin
    q <= mem[a[1:0]];
    state <= {state[2:0], state[3]};
    mem[a[3:2]] <= a;
  end
endmodule
module attributes_child(input [3:0] a, output [3:0] y);
  assign y = ~a;
endmodule
